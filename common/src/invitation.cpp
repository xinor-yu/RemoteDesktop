#include "rdp/invitation.h"

#include <cstdio>
#include <string>

namespace rdp {
namespace {

constexpr size_t kInviteMaxBytes = 64 * 1024;

std::string TrimCopy(const std::string& s) {
  size_t b = 0;
  size_t e = s.size();
  auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF && static_cast<unsigned char>(s[1]) == 0xBB &&
      static_cast<unsigned char>(s[2]) == 0xBF) {
    b = 3;
  }
  while (b < e && space(s[b])) ++b;
  while (e > b && space(s[e - 1])) --e;
  return s.substr(b, e - b);
}

// Depth-first collection of <L P= N=> endpoints under a transport <T> block.
void CollectEndpoints(const xml::Node& n, std::vector<xml::Node>& out) {
  for (const auto& c : n.children) {
    if (c.Is("L") && c.Attr("P") && c.Attr("N")) out.push_back(c);
    CollectEndpoints(c, out);
  }
}

int ParsePort(const std::string& s) {
  if (s.empty() || s.size() > 5) return 0;
  int v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return 0;
    v = v * 10 + (c - '0');
  }
  if (v <= 0 || v > 65535) return 0;
  return v;
}

}  // namespace

const char* InviteErrorName(InviteError e) {
  switch (e) {
    case InviteError::kNone: return "NONE";
    case InviteError::kEmpty: return "EMPTY";
    case InviteError::kTooLarge: return "TOO_LARGE";
    case InviteError::kInvalidXml: return "INVALID_XML";
    case InviteError::kNoRoot: return "NO_ROOT";
    case InviteError::kNotAnInvitation: return "NOT_AN_INVITATION";
    case InviteError::kNoEndpoint: return "NO_ENDPOINT";
    case InviteError::kBadEndpoint: return "BAD_ENDPOINT";
    case InviteError::kUnsupportedForm: return "UNSUPPORTED_FORM";
    default: return "UNKNOWN";
  }
}

bool LooksLikeInvitation(const std::string& s) {
  const std::string t = TrimCopy(s);
  if (t.size() < 4) return false;
  if (t[0] != '<') return false;
  const char c1 = (t[1] >= 'A' && t[1] <= 'Z') ? static_cast<char>(t[1] - 'A' + 'a') : t[1];
  return c1 == 'e' && (t[2] == '>' || t[2] == ' ' || t[2] == '\t' || t[2] == '\r' || t[2] == '\n' || t[2] == '/');
}

bool Invitation::Parse(const std::string& xmlText, InviteError* err, std::string* detail) {
  auto fail = [&](InviteError e, const char* why) {
    if (err) *err = e;
    if (detail) *detail = why;
    endpoints_.clear();
    original_.clear();
    return false;
  };
  if (err) *err = InviteError::kNone;
  if (detail) detail->clear();

  if (xmlText.empty()) return fail(InviteError::kEmpty, "empty invitation");
  if (xmlText.size() > kInviteMaxBytes) return fail(InviteError::kTooLarge, "invitation exceeds 64 KiB");
  if (!LooksLikeInvitation(xmlText)) return fail(InviteError::kNotAnInvitation, "root is not <E>");

  std::string xerr;
  if (!xml::Parse(xmlText, &doc_, &xerr)) {
    if (err) *err = InviteError::kInvalidXml;
    if (detail) *detail = xerr;
    return false;
  }
  if (!doc_.root.Is("E")) return fail(InviteError::kNotAnInvitation, "root element is not <E>");

  std::vector<xml::Node> found;
  CollectEndpoints(doc_.root, found);
  if (found.empty()) return fail(InviteError::kNoEndpoint, "no <L P= N=> endpoint found");

  endpoints_.clear();
  for (const auto& n : found) {
    InviteEndpoint ep;
    ep.address = *n.Attr("N");
    ep.port = ParsePort(*n.Attr("P"));
    if (ep.port == 0) return fail(InviteError::kBadEndpoint, "endpoint port is not a valid TCP port");
    if (ep.address.empty()) return fail(InviteError::kBadEndpoint, "endpoint address is empty");
    endpoints_.push_back(ep);
  }
  original_ = xmlText;
  return true;
}

std::string Invitation::GroupId() const {
  const xml::Node* a = doc_.root.FindChild("A");
  if (!a) return std::string();
  return a->AttrOr("ID", std::string());
}

bool Invitation::RewriteToLoopback(const std::string& address, int port, std::string* out, InviteError* err,
                                   std::string* detail) const {
  auto fail = [&](InviteError e, const char* why) {
    if (err) *err = e;
    if (detail) *detail = why;
    if (out) out->clear();
    return false;
  };
  if (err) *err = InviteError::kNone;
  if (detail) detail->clear();
  if (!out) return fail(InviteError::kUnsupportedForm, "null output");
  if (original_.empty()) return fail(InviteError::kEmpty, "not parsed");
  if (address.empty()) return fail(InviteError::kBadEndpoint, "empty rewrite address");
  if (port <= 0 || port > 65535) return fail(InviteError::kBadEndpoint, "rewrite port out of range");

  xml::Document copy = doc_;

  // Rewrite every <T> transport block: drop its existing endpoints, add one loopback.
  struct Rewriter {
    const std::string& address;
    int port;
    int rewritten = 0;
    void Visit(xml::Node* n) {
      for (auto& c : n->children) Visit(&c);
      if (!n->Is("T")) return;
      bool hadEndpoint = false;
      for (auto it = n->children.begin(); it != n->children.end();) {
        if (it->Is("L") && it->Attr("P") && it->Attr("N")) {
          it = n->children.erase(it);
          hadEndpoint = true;
        } else {
          ++it;
        }
      }
      if (hadEndpoint) {
        xml::Node& l = n->AddChild("L");
        l.SetAttr("P", std::to_string(port));
        l.SetAttr("N", address);
        ++rewritten;
      }
    }
  } rewriter{address, port};
  rewriter.Visit(&copy.root);

  if (rewriter.rewritten == 0) {
    // No <T> wrapper: rewrite <L> endpoints in place at the root level.
    for (auto it = copy.root.children.begin(); it != copy.root.children.end();) {
      if (it->Is("L") && it->Attr("P") && it->Attr("N")) {
        it = copy.root.children.erase(it);
        ++rewriter.rewritten;
      } else {
        ++it;
      }
    }
    if (rewriter.rewritten > 0) {
      xml::Node& l = copy.root.AddChild("L");
      l.SetAttr("P", std::to_string(port));
      l.SetAttr("N", address);
    }
  }
  if (rewriter.rewritten == 0) return fail(InviteError::kNoEndpoint, "nothing to rewrite");

  std::string text = copy.Serialize();
  if (text.empty()) return fail(InviteError::kUnsupportedForm, "serialization produced empty output");

  // Defensive self check: the rewritten document must parse again and expose
  // exactly the loopback endpoint. A failure here is a code bug, not user input.
  Invitation verify;
  InviteError verr = InviteError::kNone;
  std::string vdetail;
  if (!verify.Parse(text, &verr, &vdetail)) {
    return fail(InviteError::kUnsupportedForm, "rewritten invitation failed self check");
  }
  if (verify.Endpoints().empty() || verify.Endpoints().front().port != port) {
    return fail(InviteError::kUnsupportedForm, "rewritten invitation has unexpected endpoint");
  }
  *out = std::move(text);
  if (detail) *detail = "rewritten=" + std::to_string(rewriter.rewritten);
  return true;
}

}  // namespace rdp

