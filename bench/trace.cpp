#include "trace.h"

#include <cctype>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace bench {

namespace {

// Encodes a BMP code point as UTF-8, appending to `out`. Surrogate pairs
// aren't handled: trace.json is emitted by Python's json.dump, which only
// uses backslash-u escapes for control characters, and this dataset's only
// control character is the newline, which json.dump emits as the plain
// two-character backslash-n escape (handled separately above by the 'n'
// case), never as a backslash-u escape. A full surrogate-pair decode path
// is therefore dead code for this loader's actual input and is
// deliberately left unimplemented.
void appendUtf8(std::string& out, unsigned code) {
    if (code < 0x80) {
        out += static_cast<char>(code);
    } else if (code < 0x800) {
        out += static_cast<char>(0xC0 | (code >> 6));
        out += static_cast<char>(0x80 | (code & 0x3F));
    } else {
        out += static_cast<char>(0xE0 | (code >> 12));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    }
}

// Minimal recursive-descent-ish JSON cursor, scoped to exactly the
// object/array/string/unsigned-integer subset trace.json uses -- see
// trace.h's header comment.
class JsonCursor {
public:
    explicit JsonCursor(const std::string& src) : src_(src) {}

    void skipWs() {
        while (pos_ < src_.size() && std::isspace(static_cast<unsigned char>(src_[pos_])))
            ++pos_;
    }

    void expect(char c) {
        skipWs();
        if (pos_ >= src_.size() || src_[pos_] != c) {
            throw std::runtime_error("bench::loadTrace: expected '" + std::string(1, c) +
                                     "' at offset " + std::to_string(pos_));
        }
        ++pos_;
    }

    bool tryConsume(char c) {
        skipWs();
        if (pos_ < src_.size() && src_[pos_] == c) {
            ++pos_;
            return true;
        }
        return false;
    }

    std::string parseString() {
        expect('"');
        std::string out;
        while (true) {
            if (pos_ >= src_.size())
                throw std::runtime_error("bench::loadTrace: unterminated string");
            const char c = src_[pos_++];
            if (c == '"')
                break;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (pos_ >= src_.size())
                throw std::runtime_error("bench::loadTrace: unterminated escape");
            const char e = src_[pos_++];
            switch (e) {
            case '"':
                out += '"';
                break;
            case '\\':
                out += '\\';
                break;
            case '/':
                out += '/';
                break;
            case 'b':
                out += '\b';
                break;
            case 'f':
                out += '\f';
                break;
            case 'n':
                out += '\n';
                break;
            case 'r':
                out += '\r';
                break;
            case 't':
                out += '\t';
                break;
            case 'u':
                appendUtf8(out, parseHex4());
                break;
            default:
                throw std::runtime_error("bench::loadTrace: invalid escape '\\" +
                                         std::string(1, e) + "'");
            }
        }
        return out;
    }

    std::size_t parseUInt() {
        skipWs();
        const std::size_t start = pos_;
        while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_])))
            ++pos_;
        if (pos_ == start)
            throw std::runtime_error("bench::loadTrace: expected a number at offset " +
                                     std::to_string(start));
        return static_cast<std::size_t>(std::stoull(src_.substr(start, pos_ - start)));
    }

private:
    unsigned parseHex4() {
        if (pos_ + 4 > src_.size())
            throw std::runtime_error("bench::loadTrace: truncated \\u escape");
        unsigned code = 0;
        for (int i = 0; i < 4; ++i) {
            const char h = src_[pos_++];
            code <<= 4;
            if (h >= '0' && h <= '9')
                code |= static_cast<unsigned>(h - '0');
            else if (h >= 'a' && h <= 'f')
                code |= static_cast<unsigned>(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F')
                code |= static_cast<unsigned>(h - 'A' + 10);
            else
                throw std::runtime_error("bench::loadTrace: invalid \\u escape digit");
        }
        return code;
    }

    const std::string& src_;
    std::size_t pos_ = 0;
};

} // namespace

std::size_t Trace::insertCount() const {
    std::size_t n = 0;
    for (const TraceEdit& e : edits) {
        if (!e.ins.empty())
            ++n;
    }
    return n;
}

std::size_t Trace::deleteCount() const {
    std::size_t n = 0;
    for (const TraceEdit& e : edits) {
        if (e.del > 0)
            ++n;
    }
    return n;
}

Trace loadTrace(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error("bench::loadTrace: cannot open '" + path +
                                 "' -- run bench/fetch_trace.sh first");
    std::ostringstream buf;
    buf << in.rdbuf();
    const std::string content = buf.str();

    JsonCursor cur(content);
    Trace trace;
    bool haveFinalText = false;
    bool haveEdits = false;

    cur.expect('{');
    if (!cur.tryConsume('}')) {
        while (true) {
            const std::string key = cur.parseString();
            cur.expect(':');
            if (key == "finalText") {
                trace.finalText = cur.parseString();
                haveFinalText = true;
            } else if (key == "edits") {
                cur.expect('[');
                if (!cur.tryConsume(']')) {
                    while (true) {
                        cur.expect('[');
                        TraceEdit edit;
                        edit.pos = cur.parseUInt();
                        cur.expect(',');
                        edit.del = cur.parseUInt();
                        cur.expect(',');
                        edit.ins = cur.parseString();
                        cur.expect(']');
                        trace.edits.push_back(std::move(edit));
                        if (!cur.tryConsume(','))
                            break;
                    }
                    cur.expect(']');
                }
                haveEdits = true;
            } else {
                throw std::runtime_error("bench::loadTrace: unexpected key '" + key + "'");
            }
            if (!cur.tryConsume(','))
                break;
        }
        cur.expect('}');
    }

    if (!haveFinalText || !haveEdits)
        throw std::runtime_error("bench::loadTrace: trace.json is missing required fields");

    return trace;
}

} // namespace bench
