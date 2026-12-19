#include "rdp_client/invite_reader.h"

#include "rdp/log.h"
#include "rdp/protocol.h"
#include "rdp_client/util.h"

namespace rdpc {

bool InviteReader::ReadAndParse(rdp::Socket& data, int timeoutMs, Result* out, std::string* err) {
  if (err) err->clear();
  if (!out) {
    if (err) *err = "内部错误：空输出";
    return false;
  }
  *out = Result();
  if (!data.valid()) {
    if (err) *err = "数据通道未就绪";
    return false;
  }

  std::string payload;
  rdp::NetError ne;
  const rdp::IoResult r = rdp::proto::ReadInvitePrelude(data, &payload, rdp::proto::kMaxPayload, timeoutMs, &ne);
  if (r != rdp::IoResult::kOk) {
    const char* why =
        (r == rdp::IoResult::kTimeout) ? "TIMEOUT" : (r == rdp::IoResult::kEof) ? "EOF" : "BAD_PRELUDE";
    rdp::Logger::Instance().Error("invite.error", rdp::Fields().Add("why", why)
                                                      .Add("wsa", Num(ne.code))
                                                      .Add("detail", ne.text)
                                                      .str());
    if (err) {
      if (r == rdp::IoResult::kTimeout) {
        *err = "读取 invitation 超时（10s）";
      } else if (r == rdp::IoResult::kEof) {
        *err = "被控端在发送 invitation 前关闭了隧道";
      } else {
        *err = "invitation 前导帧非法: " + ne.text;
      }
    }
    return false;
  }

  rdp::Logger::Instance().Info("invite.prelude",
                               rdp::Fields().Add("len", Num(static_cast<long long>(payload.size())))
                                   .Add("sha8", rdp::Sha8(payload))
                                   .str());

  if (!rdp::LooksLikeInvitation(payload)) {
    rdp::Logger::Instance().Error("invite.error",
                                  rdp::Fields().Add("why", "NOT_XML").Add("sha8", rdp::Sha8(payload)).str());
    if (err) *err = "对端未发送 XML invitation（疑似直接开始了 RDP 字节流），已终止";
    return false;
  }

  rdp::InviteError ierr = rdp::InviteError::kNone;
  std::string detail;
  if (!out->invitation.Parse(payload, &ierr, &detail)) {
    rdp::Logger::Instance().Error("invite.error", rdp::Fields().Add("why", rdp::InviteErrorName(ierr))
                                                      .Add("detail", detail)
                                                      .Add("sha8", rdp::Sha8(payload))
                                                      .str());
    if (err) *err = std::string("invitation 格式不支持（") + rdp::InviteErrorName(ierr) + "）: " + detail;
    return false;
  }
  out->raw = std::move(payload);
  out->endpointCount = out->invitation.EndpointCount();
  out->groupId = out->invitation.GroupId();
  rdp::Logger::Instance().Info("invite.parsed",
                               rdp::Fields().Add("len", Num(static_cast<long long>(out->raw.size())))
                                   .Add("sha8", rdp::Sha8(out->raw))
                                   .Add("endpoints", Num(out->endpointCount))
                                   .Add("group", out->groupId)
                                   .str());
  return true;
}

bool InviteReader::Rewrite(const Result& parsed, const std::string& bindAddress, int bindPort, Result* out,
                           std::string* err) {
  if (err) err->clear();
  if (!out) {
    if (err) *err = "内部错误：空输出";
    return false;
  }
  *out = parsed;
  out->rewritten.clear();
  if (bindPort <= 0 || bindPort > 65535) {
    if (err) *err = "本地代理端口非法";
    return false;
  }
  rdp::InviteError ierr = rdp::InviteError::kNone;
  std::string detail;
  if (!parsed.invitation.RewriteToLoopback(bindAddress, bindPort, &out->rewritten, &ierr, &detail)) {
    rdp::Logger::Instance().Error("invite.error", rdp::Fields().Add("why", rdp::InviteErrorName(ierr))
                                                      .Add("detail", detail)
                                                      .Add("bind", bindAddress + ":" + Num(bindPort))
                                                      .str());
    if (err) *err = std::string("invitation 回环改写失败（") + rdp::InviteErrorName(ierr) + "）: " + detail;
    return false;
  }
  rdp::Logger::Instance().Info("invite.rewritten",
                               rdp::Fields().Add("len", Num(static_cast<long long>(out->rewritten.size())))
                                   .Add("sha8", rdp::Sha8(out->rewritten))
                                   .Add("endpoints", Num(parsed.invitation.EndpointCount()))
                                   .Add("bind", bindAddress + ":" + Num(bindPort))
                                   .Add("detail", detail)
                                   .str());
  return true;
}

bool InviteReader::ReadAndRewrite(rdp::Socket& data, const std::string& bindAddress, int bindPort, int timeoutMs,
                                  Result* out, std::string* err) {
  Result parsed;
  if (!ReadAndParse(data, timeoutMs, &parsed, err)) return false;
  return Rewrite(parsed, bindAddress, bindPort, out, err);
}

}  // namespace rdpc
