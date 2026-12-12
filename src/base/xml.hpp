// Small tolerant XML parser (DOM). Good for RSS/Atom feeds and similar
// documents; not a validating parser. No external entities, no DTDs.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mn {

struct XmlNode {
    std::string name;   // element name including any prefix ("atom:link")
    std::vector<std::pair<std::string, std::string>> attrs;
    std::string text;   // concatenated character data directly inside this element
    std::vector<std::unique_ptr<XmlNode>> children;

    const std::string* attr(std::string_view key) const;
    // First child with this name (exact match, or local name if `key` has no prefix).
    const XmlNode* child(std::string_view key) const;
    std::vector<const XmlNode*> children_named(std::string_view key) const;
    // Text of the named child, trimmed; empty when missing.
    std::string child_text(std::string_view key) const;
    std::string_view local_name() const;
};

// Returns the root element, or nullopt with *error set.
std::unique_ptr<XmlNode> parse_xml(std::string_view text, std::string* error = nullptr);

}  // namespace mn
