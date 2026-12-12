#include "tracker/xml.hpp"

#include "base/encoding.hpp"
#include "base/strings.hpp"

namespace mn::tracker::xml {

namespace {

std::string_view local_name(std::string_view qname) {
    auto colon = qname.rfind(':');
    return colon == std::string_view::npos ? qname : qname.substr(colon + 1);
}

bool is_name_char(char c) {
    return !(c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '/' || c == '>' || c == '<' || c == '=');
}

class Parser {
public:
    Parser(std::string_view s, const Limits& lim) : s_(s), lim_(lim) {}

    bool run(Node& root) {
        std::vector<std::string> open;
        content(root, open, 0);
        return !failed_ && nodes_ > 0;
    }

private:
    bool at(std::string_view prefix) const { return s_.substr(pos_, prefix.size()) == prefix; }

    void skip_past(std::string_view terminator, size_t from) {
        size_t e = s_.find(terminator, from);
        pos_ = e == std::string_view::npos ? s_.size() : e + terminator.size();
    }

    void skip_declaration() {  // <!DOCTYPE ... [ ... ]>
        int bracket = 0;
        char quote = 0;
        for (size_t i = pos_ + 2; i < s_.size(); ++i) {
            char c = s_[i];
            if (quote) {
                if (c == quote) quote = 0;
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '[') {
                ++bracket;
            } else if (c == ']') {
                if (bracket > 0) --bracket;
            } else if (c == '>' && bracket == 0) {
                pos_ = i + 1;
                return;
            }
        }
        pos_ = s_.size();
    }

    void content(Node& parent, std::vector<std::string>& open, int depth) {
        std::string text;
        auto finish = [&] { parent.text = std::string(trim(text)); };
        while (pos_ < s_.size() && !failed_) {
            if (s_[pos_] != '<') {
                size_t lt = s_.find('<', pos_);
                if (lt == std::string_view::npos) lt = s_.size();
                text += decode_entities(s_.substr(pos_, lt - pos_));
                pos_ = lt;
                continue;
            }
            if (at("<!--")) {
                skip_past("-->", pos_ + 4);
                continue;
            }
            if (at("<![CDATA[")) {
                size_t start = pos_ + 9;
                size_t e = s_.find("]]>", start);
                size_t end = e == std::string_view::npos ? s_.size() : e;
                text.append(s_.substr(start, end - start));
                pos_ = e == std::string_view::npos ? s_.size() : e + 3;
                continue;
            }
            if (at("<?")) {
                skip_past("?>", pos_ + 2);
                continue;
            }
            if (at("<!")) {
                skip_declaration();
                continue;
            }
            if (at("</")) {
                size_t e = s_.find('>', pos_ + 2);
                if (e == std::string_view::npos) {
                    pos_ = s_.size();
                    break;
                }
                std::string_view name = local_name(trim(s_.substr(pos_ + 2, e - pos_ - 2)));
                size_t match = open.size();
                for (size_t k = open.size(); k-- > 0;) {
                    if (iequals(open[k], name)) {
                        match = k;
                        break;
                    }
                }
                if (match == open.size()) {  // stray end tag
                    pos_ = e + 1;
                    continue;
                }
                if (match + 1 == open.size()) pos_ = e + 1;  // closes this element
                // Otherwise it closes an ancestor: leave it for them.
                finish();
                return;
            }
            // Start tag.
            size_t name_start = pos_ + 1;
            size_t i = name_start;
            while (i < s_.size() && is_name_char(s_[i])) ++i;
            if (i == name_start) {  // a lone '<' in text
                text += '<';
                ++pos_;
                continue;
            }
            std::string_view qname = s_.substr(name_start, i - name_start);
            char quote = 0;
            for (; i < s_.size(); ++i) {
                char c = s_[i];
                if (quote) {
                    if (c == quote) quote = 0;
                } else if (c == '"' || c == '\'') {
                    quote = c;
                } else if (c == '>') {
                    break;
                }
            }
            if (i >= s_.size()) {  // unterminated tag
                pos_ = s_.size();
                break;
            }
            bool self_closing = s_[i - 1] == '/';
            pos_ = i + 1;
            if (++nodes_ > lim_.max_nodes) {
                failed_ = true;
                return;
            }
            Node child;
            child.name = std::string(local_name(qname));
            if (!self_closing) {
                if (depth + 1 > lim_.max_depth) {
                    failed_ = true;
                    return;
                }
                open.push_back(child.name);
                content(child, open, depth + 1);
                open.pop_back();
            }
            parent.children.push_back(std::move(child));
        }
        finish();
    }

    std::string_view s_;
    Limits lim_;
    size_t pos_ = 0;
    size_t nodes_ = 0;
    bool failed_ = false;
};

}  // namespace

const Node* Node::child(std::string_view wanted) const {
    for (const auto& c : children)
        if (iequals(c.name, wanted)) return &c;
    return nullptr;
}

const Node* Node::find(std::string_view wanted) const {
    for (const auto& c : children) {
        if (iequals(c.name, wanted)) return &c;
        if (const Node* n = c.find(wanted)) return n;
    }
    return nullptr;
}

void Node::find_all(std::string_view wanted, std::vector<const Node*>& out) const {
    for (const auto& c : children) {
        if (iequals(c.name, wanted)) out.push_back(&c);
        c.find_all(wanted, out);
    }
}

std::string Node::child_text(std::string_view wanted) const {
    const Node* c = child(wanted);
    return c ? c->text : std::string();
}

std::optional<Node> parse(std::string_view text, const Limits& limits) {
    if (text.size() > limits.max_input) return std::nullopt;
    Node root;
    Parser p(text, limits);
    if (!p.run(root)) return std::nullopt;
    return root;
}

std::string escape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default: out += c;
        }
    }
    return out;
}

std::string decode_entities(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') {
            out += s[i];
            continue;
        }
        size_t semi = s.find(';', i + 1);
        if (semi == std::string_view::npos || semi - i > 12) {
            out += '&';
            continue;
        }
        std::string_view ent = s.substr(i + 1, semi - i - 1);
        bool ok = true;
        if (ent == "amp") out += '&';
        else if (ent == "lt") out += '<';
        else if (ent == "gt") out += '>';
        else if (ent == "quot") out += '"';
        else if (ent == "apos") out += '\'';
        else if (ent.size() >= 2 && ent[0] == '#') {
            u32 cp = 0;
            bool hex = ent[1] == 'x' || ent[1] == 'X';
            std::string_view digits = ent.substr(hex ? 2 : 1);
            if (digits.empty()) ok = false;
            for (char c : digits) {
                int v;
                if (c >= '0' && c <= '9') v = c - '0';
                else if (hex && c >= 'a' && c <= 'f') v = c - 'a' + 10;
                else if (hex && c >= 'A' && c <= 'F') v = c - 'A' + 10;
                else {
                    ok = false;
                    break;
                }
                cp = cp * (hex ? 16u : 10u) + static_cast<u32>(v);
                if (cp > 0x10FFFF) {
                    ok = false;
                    break;
                }
            }
            if (ok && (cp == 0 || (cp >= 0xD800 && cp <= 0xDFFF))) ok = false;
            if (ok) utf8_append(out, static_cast<char32_t>(cp));
        } else {
            ok = false;
        }
        if (!ok) {
            out += '&';
            continue;
        }
        i = semi;
    }
    return out;
}

}  // namespace mn::tracker::xml
