// rdp/xml.h — minimal, dependency free, strict XML DOM (only what the RDP
// invitation needs, plus unknown-element preservation).
//
// Bounds (reject outside): input <= 64 KiB, nesting <= 32, nodes <= 2048,
// attribute value <= 8192 bytes. Parsing never guesses: malformed input fails.
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace rdp {
namespace xml {

struct Node {
  std::string name;                     // raw name, may contain a namespace prefix
  std::string prefix;                   // part before ':' ("" when absent)
  std::string local;                    // part after ':' (== name when absent)
  std::vector<std::pair<std::string, std::string>> attrs;  // insertion order preserved
  std::string text;                     // direct text content (entities decoded)
  std::vector<Node> children;

  bool Is(const char* localName) const;  // case-insensitive local-name compare
  const std::string* Attr(const char* name) const;      // case-insensitive
  std::string AttrOr(const char* name, const std::string& dflt) const;
  void SetAttr(const std::string& name, const std::string& value);  // replaces or appends
  bool RemoveAttr(const char* name);
  Node* FindChild(const char* localName);
  const Node* FindChild(const char* localName) const;
  Node& AddChild(const std::string& name);
};

struct Document {
  std::string declaration;  // raw "<?xml ...?>" if present (re-emitted verbatim)
  Node root;
  std::string Serialize() const;
};

// Returns false and fills err on malformed input.
bool Parse(const std::string& input, Document* doc, std::string* err);

// Escapes for serialization.
std::string EscapeText(const std::string& s);
std::string EscapeAttr(const std::string& s);

}  // namespace xml
}  // namespace rdp
