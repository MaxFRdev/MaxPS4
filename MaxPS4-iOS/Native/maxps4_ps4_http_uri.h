#pragma once
// libSceHttp's URI and response helpers, host side (no guest memory here):
// sceHttpUriParse / Build / Copy / Merge / Escape / Unescape / SweepPath and
// sceHttpParseStatusLine / ParseResponseHeader. Offline games still call
// them (a URL parsed at boot, a header read from a cached response): a
// missing import returned 0 without writing its outputs.
#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace maxps4::http {

constexpr int32_t out_of_memory = int32_t(0x80431022u);
constexpr int32_t invalid_value = int32_t(0x804311feu);
constexpr int32_t invalid_url = int32_t(0x80433060u);
constexpr int32_t parse_not_found = int32_t(0x80432025u);
constexpr int32_t parse_invalid_response = int32_t(0x80432060u);
constexpr int32_t parse_invalid_value = int32_t(0x804321feu);

// SCE_HTTP_URI_BUILD_WITH_*.
enum : uint32_t {
    with_scheme = 0x01, with_hostname = 0x02, with_port = 0x04, with_path = 0x08,
    with_username = 0x10, with_password = 0x20, with_query = 0x40, with_fragment = 0x80, with_all = 0xff
};

// SceHttpUriElement's strings. `opaque`: no "//" after the scheme (mailto:,
// or a relative reference); the query keeps its '?', the fragment its '#'.
struct Uri {
    bool opaque = false;
    std::string scheme, username, password, hostname, path, query, fragment;
    uint16_t port = 0;
};
// The guest element: opaque at 0, seven char* from 8, port at 64; 80 bytes.
constexpr size_t element_size = 80;

inline bool ascii_alnum(unsigned char c) { return c < 0x80 && std::isalnum(c); }

// The scheme's port when none is written: HTTP 80, HTTPS 443 (any case).
inline uint16_t default_port(std::string_view scheme) {
    auto is = [&](std::string_view name) {
        if (scheme.size() != name.size()) return false;
        for (size_t k = 0; k < name.size(); ++k)
            if (std::tolower(static_cast<unsigned char>(scheme[k])) != name[k]) return false;
        return true;
    };
    return is("https") ? 443 : is("http") ? 80 : 0;
}

// RFC 3986 remove_dot_segments for an absolute path; any other text as is.
inline std::string sweep_path(std::string_view in) {
    if (in.empty() || in[0] != '/') return std::string(in);
    std::string out;
    while (!in.empty()) {
        if (in.substr(0, 3) == "../") in.remove_prefix(3);
        else if (in.substr(0, 2) == "./") in.remove_prefix(2);
        else if (in.substr(0, 3) == "/./") in.remove_prefix(2);
        else if (in == "/.") { in = "/"; }
        else if (in.substr(0, 4) == "/../" || in == "/..") {
            in = in.size() == 3 ? std::string_view("/") : in.substr(3);
            const size_t slash = out.rfind('/');
            out.erase(slash == std::string::npos ? 0 : slash);
        } else if (in == "." || in == "..") in = {};
        else {
            const size_t next = in.find('/', in[0] == '/' ? 1 : 0);
            const size_t take = next == std::string_view::npos ? in.size() : next;
            out.append(in.substr(0, take));
            in.remove_prefix(take);
        }
    }
    return out;
}

// sceHttpUriParse's grammar: [scheme ":"] ["//"] [user[":"password]"@"]
// host-or-[v6] [":"port] path ["?"query] ["#"fragment]. The path is swept.
inline int32_t parse(std::string_view text, Uri& out) {
    out = Uri{};
    size_t at = 0;
    {
        size_t k = 0;
        while (k < 32 && k < text.size() && (ascii_alnum(text[k]) || text[k] == '+' || text[k] == '-' || text[k] == '.')) ++k;
        if (k && k < text.size() && text[k] == ':' && std::isalpha(static_cast<unsigned char>(text[0]))) {
            out.scheme = std::string(text.substr(0, k));
            at = k + 1;
        }
    }
    if (text.substr(at, 2) == "//") at += 2; else out.opaque = true;
    // user[:password]@, only when an '@' ends the user information.
    auto userinfo = [](unsigned char c) { return ascii_alnum(c) || std::strchr("!$%&'()*+,-.:;=_~", c); };
    size_t end = at, colon = std::string_view::npos;
    while (end < text.size() && text[end] != '@' && text[end] && userinfo(static_cast<unsigned char>(text[end]))) {
        if (text[end] == ':' && colon == std::string_view::npos) colon = end;
        ++end;
    }
    if (end < text.size() && text[end] == '@') {
        const size_t user_end = colon == std::string_view::npos ? end : colon;
        out.username = std::string(text.substr(at, user_end - at));
        if (colon != std::string_view::npos) out.password = std::string(text.substr(colon + 1, end - colon - 1));
        at = end + 1;
    }
    if (at < text.size() && text[at] == '[') {
        const size_t close = text.find(']', at);
        if (close == std::string_view::npos || close - at > 0xfe) return invalid_url;
        for (size_t k = at + 1; k < close; ++k)
            if (!ascii_alnum(text[k]) && !std::strchr("-._:", text[k])) return invalid_url;
        out.hostname = std::string(text.substr(at + 1, close - at - 1));
        at = close + 1;
    } else if (at >= text.size() || text[at] != '.') {
        size_t k = at;
        while (k < text.size() && (ascii_alnum(text[k]) || text[k] == '-' || text[k] == '.' || text[k] == '_')) {
            if (k - at >= 0xff) return invalid_url;
            ++k;
        }
        out.hostname = std::string(text.substr(at, k - at));
        at = k;
    }
    bool explicit_port = false;
    if (at < text.size() && text[at] == ':') {
        ++at;
        uint32_t port = 0;
        size_t digits = 0;
        while (digits < 5 && at + digits < text.size() && std::isdigit(static_cast<unsigned char>(text[at + digits])))
            port = port * 10 + uint32_t(text[at + digits++] - '0');
        if (port > 0xffff) return invalid_url;
        if (at + digits < text.size() && !std::strchr("/?#", text[at + digits])) return invalid_url;
        if (digits) { explicit_port = true; out.port = uint16_t(port); }
        at += digits;
    }
    if (!explicit_port) out.port = default_port(out.scheme);
    const size_t path_end = std::min(text.find_first_of("?#", at), text.size());
    if (path_end - at > 0x3fff) return invalid_url;
    out.path = sweep_path(text.substr(at, path_end - at));
    at = path_end;
    if (at < text.size() && text[at] == '?') {
        const size_t query_end = std::min(text.find('#', at), text.size());
        if (query_end - at > 0x3fff) return invalid_url;
        out.query = std::string(text.substr(at, query_end - at));
        at = query_end;
    }
    if (at < text.size() && text[at] == '#') {
        if (text.size() - at > 0x3fff) return invalid_url;
        out.fragment = std::string(text.substr(at));
    }
    return 0;
}

// What sceHttpUriParse asks of the pool: each of the seven strings and its NUL.
inline uint64_t pool_size(const Uri& uri) {
    return uint64_t(uri.scheme.size()) + uri.username.size() + uri.password.size() + uri.hostname.size() +
           uri.path.size() + uri.query.size() + uri.fragment.size() + 7;
}

inline std::string build(const Uri& uri, uint32_t option) {
    std::string out;
    if ((option & with_scheme) && !uri.scheme.empty()) { out += uri.scheme; out += ':'; }
    if (!uri.opaque) out += "//";
    const bool user = (option & with_username) && !uri.username.empty();
    const bool password = (option & with_password) && !uri.password.empty();
    if (user) out += uri.username;
    if (password) { out += ':'; out += uri.password; }
    if (user || password) out += '@';
    if ((option & with_hostname) && !uri.hostname.empty()) {
        const bool v6 = uri.hostname.find(':') != std::string::npos;
        if (v6) out += '[';
        out += uri.hostname;
        if (v6) out += ']';
    }
    if ((option & with_port) && uri.port && uri.port != default_port(uri.scheme)) out += ':' + std::to_string(uri.port);
    if (option & with_path) out += uri.path;
    if (option & with_query) out += uri.query;
    if (option & with_fragment) out += uri.fragment;
    return out;
}

// Percent-encoding of everything but RFC 3986's unreserved characters.
inline std::string escape(std::string_view in) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : in) {
        if (ascii_alnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += char(c);
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}
inline std::string unescape(std::string_view in) {
    auto value = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    };
    std::string out;
    for (size_t k = 0; k < in.size(); ++k) {
        if (in[k] == '%' && k + 2 < in.size() && value(in[k + 1]) >= 0 && value(in[k + 2]) >= 0) {
            out += char(value(in[k + 1]) << 4 | value(in[k + 2]));
            k += 2;
        } else out += in[k];
    }
    return out;
}

// RFC 3986 section 5.2: `relative` resolved against `base`.
inline int32_t merge(std::string_view base, std::string_view relative, std::string& out) {
    Uri b, r;
    if (int32_t e = parse(base, b)) return e;
    if (int32_t e = parse(relative, r)) return e;
    Uri t;
    if (!r.scheme.empty()) t = r;
    else {
        t.scheme = b.scheme;
        if (!r.opaque) { // "//authority..."
            t.username = r.username; t.password = r.password; t.hostname = r.hostname;
            t.port = r.port ? r.port : default_port(t.scheme);
            t.path = r.path; t.query = r.query;
        } else {
            t.username = b.username; t.password = b.password; t.hostname = b.hostname; t.port = b.port;
            // A relative reference's text, as written: parse() took a first
            // segment of host characters for a host name.
            std::string_view rest = relative;
            const size_t cut = std::min(rest.find_first_of("?#"), rest.size());
            const std::string path(rest.substr(0, cut));
            t.query = r.query;
            if (path.empty()) { t.path = b.path; if (r.query.empty()) t.query = b.query; }
            else if (path[0] == '/') t.path = sweep_path(path);
            else {
                const size_t slash = b.path.rfind('/');
                const std::string joined = (b.hostname.size() && b.path.empty()) ? "/" + path :
                    (slash == std::string::npos ? path : b.path.substr(0, slash + 1) + path);
                t.path = sweep_path(joined[0] == '/' ? joined : "/" + joined);
            }
        }
        t.opaque = b.opaque && b.hostname.empty();
        t.fragment = r.fragment;
    }
    out = build(t, with_all);
    return 0;
}

// sceHttpParseStatusLine: "HTTP/<major>.<minor> <3 digits><reason>\n".
// Offsets in `line`; the result is the bytes up to and with the '\n'. The
// reason starts right after the code, its space included, as the firmware
// gives it (shadPS4's reading of it); a "\r" before the '\n' is left out.
struct StatusLine { int32_t major = 0, minor = 0, code = 0; size_t reason = 0, reason_length = 0; };
inline int64_t parse_status_line(std::string_view line, StatusLine& out) {
    out = StatusLine{};
    if (line.size() < 8 || line.substr(0, 5) != "HTTP/") return parse_invalid_response;
    size_t at = 5;
    auto number = [&](int32_t& value) {
        const size_t from = at;
        while (at < line.size() && std::isdigit(static_cast<unsigned char>(line[at])) && at - from < 9)
            value = value * 10 + (line[at++] - '0');
        return at > from;
    };
    if (!number(out.major) || at >= line.size() || line[at++] != '.') return parse_invalid_response;
    if (!number(out.minor) || at >= line.size() || line[at++] != ' ') return parse_invalid_response;
    if (line.size() - at < 3) return parse_invalid_response;
    for (size_t k = 0; k < 3; ++k)
        if (!std::isdigit(static_cast<unsigned char>(line[at + k]))) return parse_invalid_response;
    out.code = (line[at] - '0') * 100 + (line[at + 1] - '0') * 10 + (line[at + 2] - '0');
    at += 3;
    const size_t newline = line.find('\n', at);
    if (newline == std::string_view::npos) return parse_invalid_response;
    out.reason = at;
    out.reason_length = newline - at - (newline > at && line[newline - 1] == '\r' ? 1 : 0);
    return int64_t(newline + 1);
}

// sceHttpParseResponseHeader: the value of `field` (any case) at a line's
// start, leading blanks skipped, continuation lines included, its last
// "\r" left out. The result is the end of its line (past the '\n'); an empty
// value gives no pointer and 0.
struct HeaderValue { bool present = false; size_t at = 0, length = 0; };
inline int64_t parse_response_header(std::string_view header, std::string_view field, HeaderValue& out) {
    out = HeaderValue{};
    auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f'; };
    size_t value = std::string_view::npos;
    for (size_t line = 0; line < header.size();) {
        if (!blank(header[line]) && header.size() - line > field.size() && header[line + field.size()] == ':') {
            bool same = true;
            for (size_t k = 0; k < field.size() && same; ++k)
                same = std::tolower(static_cast<unsigned char>(header[line + k])) == std::tolower(static_cast<unsigned char>(field[k]));
            if (same) { value = line + field.size() + 1; break; }
        }
        const size_t next = header.find('\n', line);
        if (next == std::string_view::npos) break;
        line = next + 1;
    }
    if (value == std::string_view::npos) return parse_not_found;
    while (value < header.size() && (header[value] == ' ' || header[value] == '\t' || header[value] == '\r')) ++value;
    size_t end = value, line_end = header.size();
    for (size_t scan = value; scan < header.size();) {
        const size_t newline = header.find('\n', scan);
        if (newline == std::string_view::npos) { end = header.size(); line_end = header.size(); break; }
        if (newline + 1 < header.size() && (header[newline + 1] == ' ' || header[newline + 1] == '\t')) { scan = newline + 1; continue; }
        end = newline > value && header[newline - 1] == '\r' ? newline - 1 : newline;
        line_end = newline + 1;
        break;
    }
    if (end <= value) return 0;
    out.present = true; out.at = value; out.length = end - value;
    return int64_t(line_end);
}

} // namespace maxps4::http
