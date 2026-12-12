// A tiny, tolerant XML reader for UPnP device descriptions and SOAP replies.
//
// Not a validating parser: it builds a small element tree, ignores
// attributes, processing instructions, comments and DOCTYPEs, decodes the
// standard entities and numeric character references, accepts CDATA, strips
// namespace prefixes from element names ("s:Envelope" -> "Envelope") and
// recovers from mismatched or missing end tags the way browsers do (an end tag
// closes the nearest open element with that name; stray end tags are
// ignored). Size, depth and node-count limits make hostile input harmless.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mn::tracker::xml {

struct Node {
    std::string name;  // local name (prefix stripped), case as written
    std::string text;  // concatenated, entity-decoded, trimmed character data
    std::vector<Node> children;

    // First direct child with this local name (ASCII case-insensitive).
    const Node* child(std::string_view local_name) const;
    // First descendant (depth-first, pre-order, excluding this node).
    const Node* find(std::string_view local_name) const;
    // All descendants with this name, in document order.
    void find_all(std::string_view local_name, std::vector<const Node*>& out) const;
    // Text of the first direct child with this name ("" when absent).
    std::string child_text(std::string_view local_name) const;
};

struct Limits {
    size_t max_input = 512 * 1024;
    size_t max_nodes = 20000;
    int max_depth = 48;
};

// Returns a synthetic root node (empty name) whose children are the
// document's top-level elements, or nullopt if the input exceeds the limits
// or contains no element at all.
std::optional<Node> parse(std::string_view text, const Limits& limits = {});

// Escapes &, <, >, " and ' for element text and attribute values.
std::string escape(std::string_view s);
// Decodes &amp; &lt; &gt; &quot; &apos; &#NN; &#xNN; (unknown entities are kept literally).
std::string decode_entities(std::string_view s);

}  // namespace mn::tracker::xml
