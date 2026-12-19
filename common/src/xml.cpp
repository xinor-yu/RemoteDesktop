#include "rdp/xml.h"

#include <cstddef>
#include <cstdio>

namespace rdp {
namespace xml {
namespace {

constexpr size_t kMaxInput = 64 * 1024;
constexpr size_t kMaxDepth = 32;
constexpr size_t kMaxNodes = 2048;
constexpr size_t kMaxAttrValue = 8192;
constexpr size_t kMaxNameLen = 64;

bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
bool IsNameStart(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == ':';
}
bool IsNameChar(char c) {
  return IsNameStart(c) || (c >= '0' && c <= '9') || c == '-' || c == '.';
}
char Lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

std::string LowerAscii(const std::string& s) {
  std::string o(s);
  for (char& c : o) c = Lower(c);
  return o;
}

class Parser {
 public:
  Parser(const std::string& input) : s_(input) {}

  bool Run(Document* doc, std::string* err) {
    if (s_.size() > kMaxInput) {
      Fail("input exceeds 64 KiB");
      return Report(err);
    }
    size_t pos = 0;
    if (s_.size() >= 3 && static_cast<unsigned char>(s_[0]) == 0xEF &&
        static_cast<unsigned char>(s_[1]) == 0xBB && static_cast<unsigned char>(s_[2]) == 0xBF) {
      pos = 3;
    }
    i_ = pos;

    // preamble: whitespace, comments, doctype, xml declaration
    for (;;) {
      SkipSpace();
      if (i_ + 1 >= s_.size()) break;
      if (s_.compare(i_, 4, "<!--") == 0) {
        if (!SkipComment()) return Report(err);
        continue;
      }
      if (s_.compare(i_, 2, "<?") == 0) {
        size_t end = s_.find("?>", i_);
        if (end == std::string::npos) {
          Fail("unterminated processing instruction");
          return Report(err);
        }
        if (doc->declaration.empty() && s_.compare(i_, 5, "<?xml") == 0) {
          doc->declaration = s_.substr(i_, end + 2 - i_);
        }
        i_ = end + 2;
        continue;
      }
      if (s_.compare(i_, 9, "<!DOCTYPE") == 0) {
        size_t end = s_.find('>', i_);
        if (end == std::string::npos) {
          Fail("unterminated doctype");
          return Report(err);
        }
        i_ = end + 1;
        continue;
      }
      break;
    }

    if (i_ >= s_.size() || s_[i_] != '<') {
      Fail("no root element");
      return Report(err);
    }
    if (!ParseElement(&doc->root, 0)) return Report(err);

    // only whitespace/comments may follow the root
    for (;;) {
      SkipSpace();
      if (i_ + 3 < s_.size() && s_.compare(i_, 4, "<!--") == 0) {
        if (!SkipComment()) return Report(err);
        continue;
      }
      break;
    }
    if (i_ != s_.size()) {
      Fail("trailing content after root element");
      return Report(err);
    }
    return true;
  }

 private:
  void Fail(const char* msg) {
    if (err_.empty()) {
      char buf[160];
      _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%s at offset %u", msg, static_cast<unsigned>(i_));
      err_ = buf;
    }
  }

  bool Report(std::string* err) {
    if (err) *err = err_.empty() ? "parse error" : err_;
    return false;
  }

  void SkipSpace() {
    while (i_ < s_.size() && IsSpace(s_[i_])) ++i_;
  }

  bool SkipComment() {
    size_t end = s_.find("-->", i_ + 4);
    if (end == std::string::npos) {
      Fail("unterminated comment");
      return false;
    }
    i_ = end + 3;
    return true;
  }

  bool ParseName(std::string* out) {
    size_t start = i_;
    if (i_ >= s_.size() || !IsNameStart(s_[i_])) {
      Fail("invalid name start");
      return false;
    }
    ++i_;
    while (i_ < s_.size() && IsNameChar(s_[i_])) {
      ++i_;
      if (i_ - start > kMaxNameLen) {
        Fail("name too long");
        return false;
      }
    }
    *out = s_.substr(start, i_ - start);
    return true;
  }

  bool DecodeEntities(const std::string& in, std::string* out) {
    out->clear();
    out->reserve(in.size());
    for (size_t k = 0; k < in.size(); ++k) {
      if (in[k] != '&') {
        out->push_back(in[k]);
        continue;
      }
      size_t semi = in.find(';', k + 1);
      if (semi == std::string::npos || semi - k > 12) {
        Fail("bad entity");
        return false;
      }
      const std::string ent = in.substr(k + 1, semi - k - 1);
      if (ent == "lt") out->push_back('<');
      else if (ent == "gt") out->push_back('>');
      else if (ent == "amp") out->push_back('&');
      else if (ent == "quot") out->push_back('"');
      else if (ent == "apos") out->push_back('\'');
      else if (!ent.empty() && ent[0] == '#') {
        unsigned long code = 0;
        bool hex = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X');
        size_t start = hex ? 2 : 1;
        if (start >= ent.size()) {
          Fail("bad numeric entity");
          return false;
        }
        for (size_t j = start; j < ent.size(); ++j) {
          char c = ent[j];
          unsigned digit;
          if (c >= '0' && c <= '9') digit = static_cast<unsigned>(c - '0');
          else if (hex && c >= 'a' && c <= 'f') digit = static_cast<unsigned>(c - 'a' + 10);
          else if (hex && c >= 'A' && c <= 'F') digit = static_cast<unsigned>(c - 'A' + 10);
          else {
            Fail("bad numeric entity digit");
            return false;
          }
          code = code * (hex ? 16u : 10u) + digit;
          if (code > 0x10FFFF) {
            Fail("numeric entity out of range");
            return false;
          }
        }
        // encode as UTF-8
        if (code < 0x80) {
          out->push_back(static_cast<char>(code));
        } else if (code < 0x800) {
          out->push_back(static_cast<char>(0xC0 | (code >> 6)));
          out->push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else if (code < 0x10000) {
          out->push_back(static_cast<char>(0xE0 | (code >> 12)));
          out->push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
          out->push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else {
          out->push_back(static_cast<char>(0xF0 | (code >> 18)));
          out->push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
          out->push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
          out->push_back(static_cast<char>(0x80 | (code & 0x3F)));
        }
      } else {
        Fail("unknown entity");
        return false;
      }
      k = semi;
    }
    return true;
  }

  bool ParseElement(Node* node, size_t depth) {
    if (depth > kMaxDepth) {
      Fail("nesting too deep");
      return false;
    }
    if (++nodes_ > kMaxNodes) {
      Fail("too many nodes");
      return false;
    }
    if (i_ >= s_.size() || s_[i_] != '<') {
      Fail("expected '<'");
      return false;
    }
    ++i_;
    if (!ParseName(&node->name)) return false;
    size_t colon = node->name.find(':');
    if (colon == std::string::npos) {
      node->prefix.clear();
      node->local = node->name;
    } else {
      node->prefix = node->name.substr(0, colon);
      node->local = node->name.substr(colon + 1);
    }

    // attributes
    for (;;) {
      const size_t before = i_;
      SkipSpace();
      if (i_ >= s_.size()) {
        Fail("unexpected end in tag");
        return false;
      }
      if (s_[i_] == '>') {
        ++i_;
        break;
      }
      if (s_[i_] == '/' && i_ + 1 < s_.size() && s_[i_ + 1] == '>') {
        i_ += 2;
        return true;  // self closing
      }
      if (before == i_) {
        Fail("expected whitespace before attribute");
        return false;
      }
      std::string aname;
      if (!ParseName(&aname)) return false;
      SkipSpace();
      if (i_ >= s_.size() || s_[i_] != '=') {
        Fail("expected '=' after attribute name");
        return false;
      }
      ++i_;
      SkipSpace();
      if (i_ >= s_.size() || (s_[i_] != '"' && s_[i_] != '\'')) {
        Fail("expected quoted attribute value");
        return false;
      }
      const char quote = s_[i_++];
      const size_t start = i_;
      while (i_ < s_.size() && s_[i_] != quote) ++i_;
      if (i_ >= s_.size()) {
        Fail("unterminated attribute value");
        return false;
      }
      const std::string raw = s_.substr(start, i_ - start);
      ++i_;  // closing quote
      if (raw.size() > kMaxAttrValue) {
        Fail("attribute value too long");
        return false;
      }
      for (const auto& kv : node->attrs) {
        if (kv.first == aname) {
          Fail("duplicate attribute");
          return false;
        }
      }
      std::string decoded;
      if (!DecodeEntities(raw, &decoded)) return false;
      node->attrs.emplace_back(aname, decoded);
    }

    // content
    for (;;) {
      if (i_ >= s_.size()) {
        Fail("unterminated element");
        return false;
      }
      if (s_[i_] == '<') {
        if (s_.compare(i_, 9, "<![CDATA[") == 0) {
          size_t end = s_.find("]]>", i_ + 9);
          if (end == std::string::npos) {
            Fail("unterminated CDATA");
            return false;
          }
          node->text.append(s_, i_ + 9, end - (i_ + 9));
          i_ = end + 3;
          continue;
        }
        if (s_.compare(i_, 4, "<!--") == 0) {
          if (!SkipComment()) return false;
          continue;
        }
        if (s_.compare(i_, 2, "</") == 0) {
          i_ += 2;
          std::string closeName;
          if (!ParseName(&closeName)) return false;
          SkipSpace();
          if (i_ >= s_.size() || s_[i_] != '>') {
            Fail("expected '>' in end tag");
            return false;
          }
          ++i_;
          if (closeName != node->name) {
            Fail("mismatched end tag");
            return false;
          }
          return true;
        }
        node->children.emplace_back();
        if (!ParseElement(&node->children.back(), depth + 1)) return false;
        continue;
      }
      const size_t start = i_;
      while (i_ < s_.size() && s_[i_] != '<') ++i_;
      if (node->children.empty()) {
        std::string decoded;
        if (!DecodeEntities(s_.substr(start, i_ - start), &decoded)) return false;
        node->text.append(decoded);
      }
    }
  }

  const std::string& s_;
  size_t i_ = 0;
  size_t nodes_ = 0;
  std::string err_;
};

void SerializeNode(const Node& n, std::string* out) {
  out->push_back('<');
  out->append(n.name);
  for (const auto& kv : n.attrs) {
    out->push_back(' ');
    out->append(kv.first);
    out->append("=\"");
    out->append(EscapeAttr(kv.second));
    out->push_back('"');
  }
  if (n.children.empty() && n.text.empty()) {
    out->append("/>");
    return;
  }
  out->push_back('>');
  if (!n.text.empty()) out->append(EscapeText(n.text));
  for (const auto& c : n.children) SerializeNode(c, out);
  out->append("</");
  out->append(n.name);
  out->push_back('>');
}

}  // namespace

bool Node::Is(const char* localName) const {
  if (!localName) return false;
  return LowerAscii(local) == LowerAscii(localName);
}

const std::string* Node::Attr(const char* name) const {
  if (!name) return nullptr;
  const std::string want = LowerAscii(name);
  for (const auto& kv : attrs) {
    if (LowerAscii(kv.first) == want) return &kv.second;
  }
  return nullptr;
}

std::string Node::AttrOr(const char* name, const std::string& dflt) const {
  const std::string* v = Attr(name);
  return v ? *v : dflt;
}

void Node::SetAttr(const std::string& name, const std::string& value) {
  const std::string want = LowerAscii(name);
  for (auto& kv : attrs) {
    if (LowerAscii(kv.first) == want) {
      kv.second = value;
      return;
    }
  }
  attrs.emplace_back(name, value);
}

bool Node::RemoveAttr(const char* name) {
  const std::string want = LowerAscii(name);
  for (size_t k = 0; k < attrs.size(); ++k) {
    if (LowerAscii(attrs[k].first) == want) {
      attrs.erase(attrs.begin() + static_cast<long>(k));
      return true;
    }
  }
  return false;
}

Node* Node::FindChild(const char* localName) {
  for (auto& c : children) {
    if (c.Is(localName)) return &c;
  }
  return nullptr;
}

const Node* Node::FindChild(const char* localName) const {
  for (const auto& c : children) {
    if (c.Is(localName)) return &c;
  }
  return nullptr;
}

Node& Node::AddChild(const std::string& name) {
  children.emplace_back();
  Node& n = children.back();
  n.name = name;
  n.prefix.clear();
  n.local = name;
  return n;
}

std::string Document::Serialize() const {
  std::string out;
  if (!declaration.empty()) out.append(declaration);
  SerializeNode(root, &out);
  return out;
}

bool Parse(const std::string& input, Document* doc, std::string* err) {
  if (!doc) return false;
  doc->declaration.clear();
  doc->root = Node{};
  Parser p(input);
  return p.Run(doc, err);
}

std::string EscapeText(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    switch (c) {
      case '&': out.append("&amp;"); break;
      case '<': out.append("&lt;"); break;
      case '>': out.append("&gt;"); break;
      default: out.push_back(c);
    }
  }
  return out;
}

std::string EscapeAttr(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    switch (c) {
      case '&': out.append("&amp;"); break;
      case '<': out.append("&lt;"); break;
      case '>': out.append("&gt;"); break;
      case '"': out.append("&quot;"); break;
      case '\n': out.append("&#xA;"); break;
      case '\r': out.append("&#xD;"); break;
      case '\t': out.append("&#x9;"); break;
      default: out.push_back(c);
    }
  }
  return out;
}

}  // namespace xml
}  // namespace rdp
