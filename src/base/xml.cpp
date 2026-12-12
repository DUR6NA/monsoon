#include "base/xml.hpp"

#include "base/encoding.hpp"
#include "base/strings.hpp"

namespace mn {

namespace {
std::string_view local(std::string_view n) {
    auto c = n.find(':');
    return c == std::string_view::npos ? n : n.substr(c + 1);
}
bool name_match(std::string_view node, std::string_view key) {
    if (node == key) return true;
    return key.find(':') == std::string_view::npos && local(node) == key;
}

struct Parser {
    std::string_view s;
    size_t i = 0;
    std::string err;
    int depth = 0;

    bool fail(const char* m) {
        if (err.empty()) err = std::string(m) + " at offset " + std::to_string(i);
        return false;
    }
    bool starts(std::string_view p) const { return s.substr(i, p.size()) == p; }
    void skip_ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    }
    static bool name_char(char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ':' || c == '_' ||
               c == '-' || c == '.' || static_cast<unsigned char>(c) >= 0x80;
    }
    std::string name() {
        size_t b = i;
        while (i < s.size() && name_char(s[i])) ++i;
        return std::string(s.substr(b, i - b));
    }
    void decode_into(std::string& out, std::string_view raw) {
        for (size_t k = 0; k < raw.size(); ++k) {
            if (raw[k] != '&') {
                out += raw[k];
                continue;
            }
            size_t semi = raw.find(';', k);
            if (semi == std::string_view::npos || semi - k > 12) {
                out += '&';
                continue;
            }
            std::string_view ent = raw.substr(k + 1, semi - k - 1);
            if (ent == "amp") out += '&';
            else if (ent == "lt") out += '<';
            else if (ent == "gt") out += '>';
            else if (ent == "quot") out += '"';
            else if (ent == "apos") out += '\'';
            else if (!ent.empty() && ent[0] == '#') {
                unsigned long cp = 0;
                bool ok = true;
                if (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')) {
                    for (char c : ent.substr(2)) {
                        int v = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
                        if (v < 0) ok = false;
                        cp = cp * 16 + static_cast<unsigned long>(std::max(v, 0));
                    }
                } else {
                    for (char c : ent.substr(1)) {
                        if (c < '0' || c > '9') ok = false;
                        cp = cp * 10 + static_cast<unsigned long>(c - '0');
                    }
                }
                if (ok && cp > 0 && cp <= 0x10FFFF) utf8_append(out, static_cast<char32_t>(cp));
                else out.append(raw.substr(k, semi - k + 1));
            } else {
                out.append(raw.substr(k, semi - k + 1));  // unknown entity kept verbatim
            }
            k = semi;
        }
    }
    bool skip_misc() {
        // comments, PIs, doctype
        while (true) {
            skip_ws();
            if (starts("<!--")) {
                auto e = s.find("-->", i + 4);
                if (e == std::string_view::npos) return fail("unterminated comment");
                i = e + 3;
            } else if (starts("<?")) {
                auto e = s.find("?>", i + 2);
                if (e == std::string_view::npos) return fail("unterminated processing instruction");
                i = e + 2;
            } else if (starts("<!DOCTYPE") || starts("<!doctype")) {
                int nest = 0;
                for (; i < s.size(); ++i) {
                    if (s[i] == '[') ++nest;
                    else if (s[i] == ']') --nest;
                    else if (s[i] == '>' && nest <= 0) {
                        ++i;
                        break;
                    }
                }
            } else {
                return true;
            }
        }
    }
    bool element(XmlNode& node) {
        if (++depth > 256) return fail("nesting too deep");
        ++i;  // '<'
        node.name = name();
        if (node.name.empty()) return fail("expected element name");
        while (true) {
            skip_ws();
            if (i >= s.size()) return fail("unterminated tag");
            if (s[i] == '/') {
                if (i + 1 < s.size() && s[i + 1] == '>') {
                    i += 2;
                    --depth;
                    return true;
                }
                return fail("bad '/'");
            }
            if (s[i] == '>') {
                ++i;
                break;
            }
            std::string an = name();
            if (an.empty()) return fail("bad attribute");
            skip_ws();
            std::string value;
            if (i < s.size() && s[i] == '=') {
                ++i;
                skip_ws();
                if (i >= s.size()) return fail("bad attribute value");
                char q = s[i];
                if (q == '"' || q == '\'') {
                    auto e = s.find(q, i + 1);
                    if (e == std::string_view::npos) return fail("unterminated attribute");
                    decode_into(value, s.substr(i + 1, e - i - 1));
                    i = e + 1;
                } else {
                    size_t b = i;
                    while (i < s.size() && s[i] != ' ' && s[i] != '>' && s[i] != '/') ++i;
                    decode_into(value, s.substr(b, i - b));
                }
            }
            node.attrs.emplace_back(std::move(an), std::move(value));
        }
        // Content
        while (i < s.size()) {
            if (starts("</")) {
                i += 2;
                (void)name();  // closing tag name; mismatches are tolerated
                skip_ws();
                if (i < s.size() && s[i] == '>') ++i;
                // Tolerate mismatched closers (common in feeds): close anyway.
                --depth;
                return true;
            }
            if (starts("<![CDATA[")) {
                auto e = s.find("]]>", i + 9);
                if (e == std::string_view::npos) return fail("unterminated CDATA");
                node.text.append(s.substr(i + 9, e - i - 9));
                i = e + 3;
                continue;
            }
            if (starts("<!--")) {
                auto e = s.find("-->", i + 4);
                if (e == std::string_view::npos) return fail("unterminated comment");
                i = e + 3;
                continue;
            }
            if (starts("<?")) {
                auto e = s.find("?>", i + 2);
                if (e == std::string_view::npos) return fail("unterminated PI");
                i = e + 2;
                continue;
            }
            if (s[i] == '<') {
                auto child = std::make_unique<XmlNode>();
                if (!element(*child)) return false;
                node.children.push_back(std::move(child));
                continue;
            }
            size_t b = i;
            while (i < s.size() && s[i] != '<') ++i;
            decode_into(node.text, s.substr(b, i - b));
        }
        --depth;
        return true;  // unterminated at EOF: tolerate
    }
};
}  // namespace

const std::string* XmlNode::attr(std::string_view key) const {
    for (const auto& [k, v] : attrs)
        if (name_match(k, key)) return &v;
    return nullptr;
}

const XmlNode* XmlNode::child(std::string_view key) const {
    for (const auto& c : children)
        if (name_match(c->name, key)) return c.get();
    return nullptr;
}

std::vector<const XmlNode*> XmlNode::children_named(std::string_view key) const {
    std::vector<const XmlNode*> out;
    for (const auto& c : children)
        if (name_match(c->name, key)) out.push_back(c.get());
    return out;
}

std::string XmlNode::child_text(std::string_view key) const {
    const XmlNode* c = child(key);
    return c ? std::string(trim(c->text)) : std::string();
}

std::string_view XmlNode::local_name() const { return local(name); }

std::unique_ptr<XmlNode> parse_xml(std::string_view text, std::string* error) {
    Parser p{text};
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF) p.i = 3;  // BOM
    if (!p.skip_misc() || p.i >= text.size() || text[p.i] != '<') {
        if (error) *error = p.err.empty() ? "no root element" : p.err;
        return nullptr;
    }
    auto root = std::make_unique<XmlNode>();
    if (!p.element(*root)) {
        if (error) *error = p.err;
        return nullptr;
    }
    return root;
}

}  // namespace mn
