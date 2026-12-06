#pragma once

#include <cstdint>
#include <cstring>

namespace esphome {
namespace sma_bluetooth {

// Access under the hub's SPP mutex. ESP-IDF discovery callbacks have no peer
// address or request ID: never overlap requests, even after a timeout/cancel.
class SppSession {
 public:
  bool begin_discovery(const uint8_t peer[6]) {
    if (discovery_pending_ || open_pending_) return false;
    memcpy(peer_, peer, sizeof(peer_));
    accepting_ = true;
    discovery_pending_ = true;
    return true;
  }
  bool finish_discovery() {
    bool wanted = discovery_pending_ && accepting_;
    discovery_pending_ = false;
    return wanted;
  }
  bool begin_open() {
    if (!accepting_ || discovery_pending_ || open_pending_) return false;
    open_pending_ = true;
    return true;
  }
  bool finish_open(bool success, const uint8_t peer[6], bool stopped) {
    bool wanted = open_pending_ && accepting_ && !stopped;
    open_pending_ = false;
    pending_handle_ = 0;
    accepting_ = false;
    return wanted && success && memcmp(peer_, peer, sizeof(peer_)) == 0;
  }
  // A failed RFCOMM connection can end with CLOSE after successful CL_INIT,
  // without ever delivering OPEN. Keep its handle distinct from a live link.
  bool client_initialized(bool success, uint32_t handle) {
    if (!open_pending_) return false;
    if (success) {
      pending_handle_ = handle;
      return false;
    }
    finish_open(false, peer_, true);
    return true;
  }
  bool close_pending(uint32_t handle) {
    if (!open_pending_ || handle == 0 || pending_handle_ != handle) return false;
    finish_open(false, peer_, true);
    return true;
  }
  void cancel() { accepting_ = false; }

 protected:
  uint8_t peer_[6]{};
  uint32_t pending_handle_{0};
  bool discovery_pending_{false};
  bool open_pending_{false};
  bool accepting_{false};
};

}  // namespace sma_bluetooth
}  // namespace esphome
