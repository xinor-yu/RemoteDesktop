// server/src/sharing.h — RDP Sharing Session (COM, STA) lifecycle.
//
// Implements API_CONTRACTS §1.1 COM rules and §7 SharingManager:
//   CLSIDFromProgID("Rdpcomapi.RDPSession") -> CoCreateInstance(IRDPSRAPISharingSession)
//   -> advise _IRDPSessionEvents via IConnectionPointContainer -> Open()
//   -> get_Invitations -> CreateInvitation -> get_ConnectionString.
//
// Every COM interface is released in Reset(), which callers must run on the STA
// thread before CoUninitialize() (P0-02 crash lesson).
#pragma once

#include <functional>
#include <string>
#include <vector>

#include <rdpencomapi.h>

#include "rdp/win32.h"

namespace rdp {
namespace server {

struct AttendeeInfo {
  long id = 0;
  std::string name;
  int control_level = 0;  // CTRL_LEVEL (1 none, 2 view, 3 interactive)
};

// Diagnostic result of the desktop sharing knobs (always recorded, even on failure).
struct DesktopConfigResult {
  int screen_width = 0;
  int screen_height = 0;
  int requested_color_depth = 0;
  HRESULT color_depth_get_hr = E_FAIL;
  long color_depth_before = 0;
  HRESULT color_depth_set_hr = E_FAIL;
  long color_depth_after = 0;
  HRESULT color_depth_after_hr = E_FAIL;
  HRESULT rect_before_hr = E_FAIL;
  long rect_before[4] = {0, 0, 0, 0};
  HRESULT rect_set_hr = E_FAIL;
  HRESULT rect_after_hr = E_FAIL;
  long rect_after[4] = {0, 0, 0, 0};
  HRESULT app_filter_hr = E_FAIL;
  bool app_filter_available = false;
  HRESULT app_filter_enabled_hr = E_FAIL;
  bool app_filter_enabled = false;
};

class SharingManager {
 public:
  struct Handlers {
    std::function<void(long id, const std::string& name, int level)> attendee_connected;
    std::function<void(long id)> attendee_disconnected;
    std::function<void(long id, int level)> attendee_updated;
    std::function<void(long id, int requested_level)> control_requested;
    std::function<void(const std::string& channel, const std::string& data, long attendee_id)>
        channel_data;
    std::function<void(long attendee_id)> channel_bound;
    std::function<void(long hr, const std::string& message)> error;
  };

  SharingManager();
  ~SharingManager();
  SharingManager(const SharingManager&) = delete;
  SharingManager& operator=(const SharingManager&) = delete;

  void SetHandlers(Handlers handlers);

  bool Create(std::string* err);  // CoCreateInstance + event advise
  bool Open(std::string* err);
  bool CreateInvitation(int attendee_limit, const std::string& auth_group, std::string* invitation,
                        std::string* err);
  // After Open()+CreateInvitation: set color depth / shared rect and record every HRESULT.
  bool ApplyDesktopSharing(int width, int height, int color_depth, DesktopConfigResult* out,
                           std::string* err);
  bool EnsureVirtualChannel(std::string* err);   // create (before Open on Win11 26200)
  bool ActivateVirtualChannel(std::string* err);  // after Open: bookkeeping
  bool GrantChannelAccess(long attendee_id, std::string* err);  // per attendee (DISPID 312)
  bool SendVirtualChannel(const std::string& bytes, long attendee_id, std::string* err);

  bool EnumerateAttendees(std::vector<AttendeeInfo>* out, std::string* err);
  bool SetControlLevel(long attendee_id, int level, std::string* err);
  int DisconnectAllAttendees(std::string* err);
  bool TerminateAttendee(long attendee_id, std::string* err);

  void Close();  // session->Close(), COM objects stay alive for later Reset()
  void Reset();  // Unadvise + Release every COM pointer (idempotent)

  bool open() const { return open_; }
  bool ready() const { return session_ != nullptr; }
  bool virtual_channel_ready() const { return channel_ != nullptr; }
  const std::string& virtual_channel_error() const { return vc_error_; }
  const std::string& invitation_text() const { return invitation_text_; }

 private:
  class Sink;

  bool GetAttendee(long id, IRDPSRAPIAttendee** out, std::string* err);
  bool EnsureAttendeeManager(std::string* err);

  IRDPSRAPISharingSession* session_ = nullptr;
  IRDPSRAPIInvitationManager* invitations_ = nullptr;
  IRDPSRAPIInvitation* invitation_ = nullptr;
  IRDPSRAPIAttendeeManager* attendees_ = nullptr;
  IRDPSRAPIVirtualChannelManager* vc_manager_ = nullptr;
  IRDPSRAPIVirtualChannel* channel_ = nullptr;
  IConnectionPointContainer* cpc_ = nullptr;
  IConnectionPoint* cp_ = nullptr;
  Sink* sink_ = nullptr;
  DWORD advise_cookie_ = 0;
  bool advised_ = false;
  bool open_ = false;
  std::string invitation_text_;
  std::string vc_error_;
  Handlers handlers_;
};

}  // namespace server
}  // namespace rdp

