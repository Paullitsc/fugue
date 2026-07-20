#include "llm_brain.h"

#include "anchor.h"
#include "fake_brain.h"

#include <cstdio>
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <optional>
#include <utility>

namespace agent {

namespace {

using json = nlohmann::json;

// libcurl requires exactly one curl_global_init()/curl_global_cleanup() pair
// per process. A function-local static is the standard thread-safe
// (Meyer's-singleton) way to run this exactly once, on first use, with
// cleanup automatically at static-destruction time -- no explicit lifetime
// management needed anywhere else in agent/.
struct CurlGlobalInit {
    CurlGlobalInit() {
        curl_global_init(CURL_GLOBAL_DEFAULT);
    }
    ~CurlGlobalInit() {
        curl_global_cleanup();
    }
};
void ensureCurlInitialized() {
    static CurlGlobalInit guard;
    (void)guard;
}

std::size_t writeCallback(char* ptr, std::size_t size, std::size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

struct HttpResult {
    bool transportOk = false;
    long httpStatus = 0;
    std::string body;
    std::string transportError; // set iff !transportOk -- curl's own error string, safe to log
                                // (never contains the API key: it describes connection/TLS/DNS
                                // failures, not request contents).
};

// POSTs `body` (already-serialized JSON) to `url` with the given headers.
// Synchronous/blocking -- fine here: called from AgentRunner's own
// reconciliation cycle, which already runs on a debounce timer measured in
// seconds, not a latency-sensitive path.
HttpResult postJson(const std::string& url,
                    const std::string& body,
                    const std::string& apiKey,
                    std::chrono::seconds timeout) {
    ensureCurlInitialized();
    HttpResult result;

    CURL* curl = curl_easy_init();
    if (!curl) {
        result.transportError = "curl_easy_init failed";
        return result;
    }

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "anthropic-version: 2023-06-01");
    // The API key is placed directly into a header libcurl owns internally
    // (curl_slist_append copies the string) and is never logged, printed,
    // or included in any error path below -- HttpResult::transportError is
    // populated solely from curl_easy_strerror(), which describes transport
    // failures (DNS/TLS/connect/timeout), never request contents.
    const std::string authHeader = "x-api-key: " + apiKey;
    headers = curl_slist_append(headers, authHeader.c_str());

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &result.body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(timeout.count()));
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);

    const CURLcode rc = curl_easy_perform(curl);
    if (rc != CURLE_OK) {
        result.transportError = curl_easy_strerror(rc);
    } else {
        result.transportOk = true;
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        result.httpStatus = status;
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return result;
}

// The JSON Schema constraining the response via output_config.format --
// guarantees the first text block is valid JSON matching this shape exactly
// (no free-text parsing, no regex extraction). See the claude-api skill's
// "Structured Outputs" section (python/claude-api/tool-use.md) for the
// json_schema request shape this mirrors.
json proposalSchema() {
    return json{
        {"type", "object"},
        {"properties",
         {{"proposals",
           {{"type", "array"},
            {"items",
             {{"type", "object"},
              {"properties",
               {{"before_excerpt", {{"type", "string"}}},
                {"replacement", {{"type", "string"}}},
                {"rationale", {{"type", "string"}}}}},
              {"required", {"before_excerpt", "replacement", "rationale"}},
              {"additionalProperties", false}}}}}}},
        {"required", {"proposals"}},
        {"additionalProperties", false},
    };
}

std::string buildPrompt(const std::string& windowedText) {
    return "You are reviewing a shared, live-edited plain text document for minimal, targeted "
           "improvements (typo fixes, unclear wording, unfinished TODOs). Propose ONLY small, "
           "surgical edits -- never rewrite whole paragraphs, never change meaning, never touch "
           "correct text. Each proposal's \"before_excerpt\" MUST be copied byte-for-byte from the "
           "document text below (so it can be located exactly) and should be as SHORT as possible "
           "while still being unambiguous (a few words, not a whole sentence, unless a whole "
           "sentence is genuinely what's wrong). If nothing needs fixing, return an empty "
           "\"proposals\" array. Do not propose more than 5 edits.\n\n"
           "Document text:\n---\n" +
           windowedText + "\n---\n";
}

// Returns the [start, size) byte range of `text` actually sent to the model
// -- the LAST config.maxDocumentChars bytes if truncated, else the whole
// thing. This is both the literal slice sent in the prompt AND the
// "recent-observation window" mapExcerptToAnchors below prefers when an
// excerpt is ambiguous (appears more than once in the full document).
std::pair<std::size_t, std::string> windowText(const std::string& text, std::size_t maxChars) {
    if (text.size() <= maxChars)
        return {0, text};
    const std::size_t start = text.size() - maxChars;
    return {start, text.substr(start)};
}

// Maps one `{before_excerpt, replacement, rationale}` item back to a
// Proposal with real CRDT anchors, or nullopt if it can't be mapped safely
// -- the "drop unmappable proposals... never guess-map an excerpt to the
// wrong location" honest failure mode plans/phase-5-ai-agent.md 5.5
// requires. Search policy: if `excerpt` occurs exactly once anywhere in
// `fullText`, use it (unambiguous). If it occurs more than once, prefer an
// occurrence that starts inside [windowStart, fullText.size()) -- the
// "recent-observation window" the excerpt was actually read from -- but
// only if EXACTLY ONE occurrence falls inside that window; any other case
// (zero occurrences, or still-multiple-within-the-window) is dropped rather
// than guessed.
std::optional<Proposal> mapExcerptToAnchors(const std::string& fullText,
                                            const std::vector<crdt::Item>& items,
                                            std::size_t windowStart,
                                            const std::string& excerpt,
                                            const std::string& replacement,
                                            const std::string& rationale) {
    if (excerpt.empty())
        return std::nullopt; // a suggestion with nothing to anchor to is unmappable by definition.

    std::vector<std::size_t> occurrences;
    std::size_t pos = 0;
    while (true) {
        const auto found = fullText.find(excerpt, pos);
        if (found == std::string::npos)
            break;
        occurrences.push_back(found);
        pos = found + 1; // allow overlapping occurrences to be found, though unlikely in practice.
    }

    std::optional<std::size_t> chosen;
    if (occurrences.size() == 1) {
        chosen = occurrences.front();
    } else if (occurrences.size() > 1) {
        std::vector<std::size_t> inWindow;
        for (std::size_t start : occurrences) {
            if (start >= windowStart)
                inWindow.push_back(start);
        }
        if (inWindow.size() == 1)
            chosen = inWindow.front();
        // Zero or multiple matches within the window: still ambiguous --
        // fall through to nullopt rather than guessing.
    }
    if (!chosen)
        return std::nullopt;

    const std::size_t start = *chosen;
    const std::size_t end = start + excerpt.size();
    return Proposal{
        .anchorStart = crdt::visibleIndexToAnchor(items, start),
        .anchorEnd = crdt::visibleIndexToAnchor(items, end),
        .originalText = excerpt,
        .replacement = replacement,
        .rationale = rationale,
    };
}

} // namespace

LlmBrain::LlmBrain(LlmConfig config) : config_(std::move(config)) {}

std::vector<Proposal> LlmBrain::propose(const DocView& view) {
    std::vector<Proposal> out;
    if (config_.apiKey.empty() || !view.items)
        return out; // defensive -- makeBrain() already avoids this path in normal use.

    const auto [windowStart, windowedText] = windowText(view.text, config_.maxDocumentChars);
    if (windowedText.empty())
        return out; // nothing to review.

    json requestBody = {
        {"model", config_.model},
        {"max_tokens", config_.maxOutputTokens},
        {"messages", json::array({{{"role", "user"}, {"content", buildPrompt(windowedText)}}})},
        {"output_config", {{"format", {{"type", "json_schema"}, {"schema", proposalSchema()}}}}},
        // Deliberately no "thinking" field: omitting it on claude-opus-4-8
        // runs WITHOUT extended thinking (see the claude-api skill's
        // Thinking & Effort table) -- appropriate for this bounded,
        // structured-output task where low latency matters more than deep
        // reasoning, and keeps API cost/latency predictable for a
        // background suggestion loop that runs on every debounce cycle.
    };

    const HttpResult result = postJson("https://api.anthropic.com/v1/messages",
                                       requestBody.dump(),
                                       config_.apiKey,
                                       config_.requestTimeout);
    if (!result.transportOk) {
        std::fprintf(
            stderr, "[agent] LlmBrain: request failed: %s\n", result.transportError.c_str());
        return out;
    }
    if (result.httpStatus != 200) {
        // Never log the response body here: on an auth failure some APIs
        // echo request fragments in error text, and this project's own
        // rule is "never included in any error message" for the key --
        // simplest safe policy is to log only the status code, never the
        // body, for any non-200 response.
        std::fprintf(
            stderr, "[agent] LlmBrain: HTTP %ld from the Messages API\n", result.httpStatus);
        return out;
    }

    json response;
    try {
        response = json::parse(result.body);
    } catch (const json::parse_error& e) {
        std::fprintf(stderr, "[agent] LlmBrain: malformed JSON response: %s\n", e.what());
        return out;
    }

    // Handle a policy refusal (HTTP 200, stop_reason == "refusal") before
    // touching content at all -- content may be empty or partial in that
    // case (see the claude-api skill's refusal handling).
    const auto stopReasonIt = response.find("stop_reason");
    if (stopReasonIt != response.end() && stopReasonIt->is_string() && *stopReasonIt == "refusal") {
        std::fprintf(stderr, "[agent] LlmBrain: request refused by safety classifiers\n");
        return out;
    }

    const auto contentIt = response.find("content");
    if (contentIt == response.end() || !contentIt->is_array()) {
        std::fprintf(stderr, "[agent] LlmBrain: response had no content array\n");
        return out;
    }

    std::string structuredText;
    for (const auto& block : *contentIt) {
        if (block.value("type", "") == "text") {
            structuredText = block.value("text", "");
            break;
        }
    }
    if (structuredText.empty())
        return out;

    json parsed;
    try {
        parsed = json::parse(structuredText);
    } catch (const json::parse_error& e) {
        // Should not happen given output_config.format's guarantee, but the
        // decode path must never crash on a malformed/unexpected response --
        // same "clean error, never UB" discipline crdt/net's own decoders
        // follow for untrusted wire input.
        std::fprintf(
            stderr, "[agent] LlmBrain: structured output wasn't valid JSON: %s\n", e.what());
        return out;
    }

    const auto proposalsIt = parsed.find("proposals");
    if (proposalsIt == parsed.end() || !proposalsIt->is_array())
        return out;

    for (const auto& item : *proposalsIt) {
        const std::string excerpt = item.value("before_excerpt", "");
        const std::string replacement = item.value("replacement", "");
        const std::string rationale = item.value("rationale", "");
        auto mapped = mapExcerptToAnchors(
            view.text, *view.items, windowStart, excerpt, replacement, rationale);
        if (mapped)
            out.push_back(std::move(*mapped));
        // else: dropped -- unmappable excerpt, never guess-mapped.
    }
    return out;
}

std::unique_ptr<IBrain> makeBrain(std::string apiKey, LlmConfig config) {
    if (apiKey.empty())
        return std::make_unique<FakeBrain>();
    config.apiKey = std::move(apiKey);
    return std::make_unique<LlmBrain>(std::move(config));
}

} // namespace agent
