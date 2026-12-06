#pragma once

/* MIT License — based on work by Lupo135, darrylb123, keerekeerweere */

#include "esphome/core/component.h"
#include "sma_protocol.h"
#include "sma_connection.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/stream_buffer.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"

#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_spp_api.h"

#include <string>
#include <vector>
#include <atomic>

#ifdef USE_SMA_HISTORY_SERVER
#include <lwip/sockets.h>
#endif

namespace esphome {
namespace sma_bluetooth {

class SmaInverterDevice;  // forward

struct InverterConfig {
  uint8_t     mac[6]{};
  std::string mac_string;
  std::string name;       // friendly name prefix for sensors
  std::string password;   // per-inverter override (empty = use defaults)
  bool password_from_cache{false};

  void parse_mac_from_string() {
    if (mac_string.size() >= 17) {
      sscanf(mac_string.c_str(), "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
             &mac[0], &mac[1], &mac[2], &mac[3], &mac[4], &mac[5]);
    }
  }
};

struct DiscoveredDevice {
  uint8_t     mac[6];
  std::string name;       // BT device name from GAP discovery
};

class SmaBluetoothHub : public Component {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  void on_shutdown() override;
  float get_setup_priority() const override { return setup_priority::AFTER_BLUETOOTH; }

  // Configuration setters (called from generated code)
  void set_discovery_enabled(bool v) { discovery_enabled_ = v; }
  void set_query_delay_ms(uint32_t v) { query_delay_ms_ = v; }
  void set_inter_inverter_delay_ms(uint32_t v) { inter_inverter_delay_ms_ = v; }
  void set_max_devices(size_t v) { max_devices_ = v; }
  void add_password(const std::string &pw) { passwords_.push_back(pw); }
  void add_inverter_config(InverterConfig entry) {
    entry.parse_mac_from_string();
    inverter_configs_.push_back(entry);
  }

  // External pause gate. While paused, the BT task opens no connections
  // (useful during OTA uploads or when inverters are unpowered).
  void set_paused(bool p);
  bool is_paused() const { return paused_; }
  bool should_stop() const { return stop_task_ || paused_; }
  bool wait_or_stop(uint32_t delay_ms) const;

  // Device registration
  void register_device(SmaInverterDevice *device);

  // BT I/O — called by device protocol methods from BT task context
  void bt_send_packet(uint8_t *data, uint16_t len);
  uint8_t bt_get_byte(uint32_t timeout_ms);
  bool bt_read_timeout() const { return read_timeout_; }
  void bt_flush_rx();

  // SPP connection management — called from BT task
  bool spp_connect(const uint8_t mac[6]);
  void spp_disconnect();
  void spp_disconnect_full(const uint8_t mac[6]);
  bool is_bt_connected() const { return bt_connected_; }

  // Discovery
  void trigger_discovery();

  // Erase NVS cache (call from on_boot lambda to force rediscovery)
  void erase_nvs_cache();

  const std::vector<std::string> &get_passwords() const { return passwords_; }
  uint32_t query_delay_ms() const { return query_delay_ms_; }

#ifdef USE_SMA_HISTORY_SERVER
  // Opt-in archive export over HTTP (history_server:)
  void set_history_port(uint16_t port) { history_port_ = port; }
  // send() until everything is written; false once the client is gone
  static bool send_all(int sock, const char *data, size_t len);
#endif

 protected:
  // Static callbacks (BT stack context)
  static void spp_callback(esp_spp_cb_event_t event, esp_spp_cb_param_t *param);
  static void gap_callback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param);

  // FreeRTOS task
  static void bt_task_entry(void *param);
  void bt_task_loop();

  // BT stack init
  bool init_bt_stack();
  EventBits_t wait_bt_event_(EventBits_t events, uint32_t timeout_ms);

  // Discovery
  void run_discovery_scan();
  bool is_configured(const uint8_t mac[6]) const;
  const InverterConfig *find_inverter_config(const uint8_t mac[6]) const;
  SmaInverterDevice *find_device_by_mac(const uint8_t mac[6]) const;
  SmaInverterDevice *create_discovered_device(const uint8_t mac[6], const std::string &bt_name);
  static bool same_mac_(const std::string &a, const std::string &b);

  // Night mode
  bool is_nighttime() const;

  // Idle wait of the BT task loop: like wait_or_stop(), but returns early
  // when an archive export request is waiting.
  bool idle_wait_(uint32_t delay_ms) const;
  bool history_pending_() const;

#ifdef USE_SMA_HISTORY_SERVER
  static void history_server_task_(void *param);
  void serve_history_client_(int sock);
  void run_history_request_();  // BT task

  uint16_t history_port_{8234};
  HistoryRequest history_req_{};          // written by the server task before history_sock_
  std::atomic<int> history_sock_{-1};     // >= 0: request waiting for the BT task
  SemaphoreHandle_t history_done_sem_{nullptr};
  TaskHandle_t history_task_handle_{nullptr};
#endif

  // Pre-create devices/sensors during setup (before API connects)
  void pre_create_devices_();
  std::vector<SmaInverterDevice *> get_devices_() const;

  // NVS cache for discovered inverter MACs (survive reboots)
  void save_cached_inverters_();
  void restore_cached_inverters_();

  // Registered devices
  std::vector<SmaInverterDevice *> devices_;
  mutable SemaphoreHandle_t device_mutex_{nullptr};
  size_t max_devices_{10};

  // Discovery results (populated in GAP callback, consumed in task)
  std::vector<DiscoveredDevice> discovered_;
  std::atomic<bool> discovery_complete_{false};
  std::atomic<bool> discovery_requested_{false};

  // FreeRTOS handles
  StreamBufferHandle_t rx_stream_buf_{nullptr};
  EventGroupHandle_t   bt_event_group_{nullptr};
  volatile TaskHandle_t bt_task_handle_{nullptr};

  // SPP state
  SemaphoreHandle_t spp_mutex_{nullptr};
  SppSession spp_session_;
  std::atomic<uint32_t> spp_handle_{0};
  uint8_t  discovered_scn_{1};
  std::atomic<bool> bt_connected_{false};
  std::atomic<bool> task_error_{false};
  std::atomic<bool> stop_task_{false};
  std::atomic<bool> paused_{false};
  bool read_timeout_{false};
  bool bt_initialized_{false};

  // Configuration
  bool discovery_enabled_{true};
  uint32_t query_delay_ms_{200};
  uint32_t inter_inverter_delay_ms_{5000};
  std::vector<std::string> passwords_;
  std::vector<InverterConfig> inverter_configs_;
  std::vector<InverterConfig> cached_inverter_configs_;  // restored from NVS

  // Reboot deferral: wait for a full poll cycle to complete before rebooting
  std::atomic<bool> reboot_pending_{false};
  std::atomic<bool> poll_cycle_complete_{false};

  // Singleton instance for static callbacks
  static SmaBluetoothHub *instance_;
};

}  // namespace sma_bluetooth
}  // namespace esphome
