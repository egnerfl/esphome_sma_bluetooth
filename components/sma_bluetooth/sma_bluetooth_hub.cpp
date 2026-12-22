/* MIT License — based on work by Lupo135, darrylb123, keerekeerweere */

#include "sma_bluetooth_hub.h"
#include "sma_inverter_device.h"
#include "esphome/core/application.h"
#include "esphome/core/log.h"
#include "esp_idf_version.h"
#include "nvs_flash.h"
#include "nvs.h"

#include <algorithm>
#include <strings.h>

namespace esphome {
namespace sma_bluetooth {

static const char *const TAG = "sma_bluetooth";

SmaBluetoothHub *SmaBluetoothHub::instance_ = nullptr;

// ============================================================
//  ESPHome lifecycle
// ============================================================

void SmaBluetoothHub::setup() {
  ESP_LOGCONFIG(TAG, "Setting up SMA Bluetooth Hub...");
  instance_ = this;
  device_mutex_ = xSemaphoreCreateMutex();
  if (device_mutex_ == nullptr) {
    mark_failed();
    return;
  }

  // Default passwords if none configured
  if (passwords_.empty()) {
    passwords_.push_back("0000");
    passwords_.push_back("1111");
  }

  // Restore cached inverter MACs from NVS (for autodiscovery persistence across reboots).
  // With discovery disabled, every inverter comes from configuration. Wipe NVS cache
  // to prevent unbounded growth across reboots.
  if (discovery_enabled_) {
    restore_cached_inverters_();
  } else {
    erase_nvs_cache();
  }

  // Pre-create devices + sensors for all known inverters (configured or cached)
  // so they are registered BEFORE the API sends list_entities to HA.
  pre_create_devices_();

  if (!init_bt_stack()) {
    ESP_LOGE(TAG, "BT stack init failed");
    mark_failed();
    return;
  }

  bt_initialized_ = true;

  // Start the FreeRTOS BT task on core 0
  if (xTaskCreatePinnedToCore(bt_task_entry, "sma_bt", 8192, this, 2,
                            (TaskHandle_t *)&bt_task_handle_, 0) != pdPASS) {
    ESP_LOGE(TAG, "Could not start BT task");
    mark_failed();
    return;
  }
  ESP_LOGI(TAG, "BT task launched");

#ifdef USE_SMA_HISTORY_SERVER
  history_done_sem_ = xSemaphoreCreateBinary();
  if (history_done_sem_ == nullptr ||
      xTaskCreatePinnedToCore(history_server_task_, "sma_history", 4096, this, 1, &history_task_handle_,
                              tskNO_AFFINITY) != pdPASS) {
    ESP_LOGE(TAG, "Could not start the archive export server");
  }
#endif
}

void SmaBluetoothHub::loop() {
  App.feed_wdt();

  // Publish sensor data from any device that has fresh data
  bool new_sensors_created = false;
  for (auto *device : get_devices_()) {
    if (device->publish_sensors()) new_sensors_created = true;
  }

  // If new auto-sensors were just created at runtime, wait for the BT task to
  // finish one full poll cycle before rebooting. This minimizes reboot count by
  // letting all discovered inverters create their sensors in one pass.
  if (new_sensors_created) {
    reboot_pending_ = true;
    poll_cycle_complete_ = false;  // clear stale signal from previous cycle
    ESP_LOGI(TAG, "New sensors created — will reboot after current poll cycle completes...");
  }

  if (reboot_pending_ && poll_cycle_complete_ && !should_stop()) {
    poll_cycle_complete_ = false;
    reboot_pending_ = false;
    ESP_LOGW(TAG, "Poll cycle complete — rebooting in 3s so Home Assistant discovers all sensors...");
    this->set_timeout("reboot_for_sensors", 3000, [this]() {
      if (should_stop()) {
        reboot_pending_ = true;
        return;
      }
      App.safe_reboot();
    });
  }

  // Monitor task health
  if (task_error_) {
    ESP_LOGE(TAG, "BT task failed to initialize");
    mark_failed();
  }
}

void SmaBluetoothHub::on_shutdown() {
  stop_task_ = true;
  set_paused(true);
}

void SmaBluetoothHub::set_paused(bool paused) {
  paused_ = paused;
  if (!paused || !spp_mutex_) return;
  xSemaphoreTake(spp_mutex_, portMAX_DELAY);
  spp_session_.cancel();
  uint32_t handle = spp_handle_;
  bt_connected_ = false;
  xSemaphoreGive(spp_mutex_);
  if (handle != 0) esp_spp_disconnect(handle);
}

void SmaBluetoothHub::dump_config() {
  ESP_LOGCONFIG(TAG, "SMA Bluetooth Hub:");
  ESP_LOGCONFIG(TAG, "  Discovery: %s", discovery_enabled_ ? "enabled" : "disabled");
  ESP_LOGCONFIG(TAG, "  Query delay: %u ms", query_delay_ms_);
  ESP_LOGCONFIG(TAG, "  Inter-inverter delay: %u ms", inter_inverter_delay_ms_);
  ESP_LOGCONFIG(TAG, "  Default passwords: %d configured", (int)passwords_.size());
  ESP_LOGCONFIG(TAG, "  Inverter configs: %d", (int)inverter_configs_.size());
  ESP_LOGCONFIG(TAG, "  Registered devices: %d", (int)get_devices_().size());
#ifdef USE_SMA_HISTORY_SERVER
  ESP_LOGCONFIG(TAG, "  Archive export: http://<device>:%u/history", history_port_);
#endif
  ESP_LOGCONFIG(TAG, "  Free heap: %u bytes", esp_get_free_heap_size());
}

void SmaBluetoothHub::register_device(SmaInverterDevice *device) {
  if (device_mutex_) xSemaphoreTake(device_mutex_, portMAX_DELAY);
  devices_.push_back(device);
  if (device_mutex_) xSemaphoreGive(device_mutex_);
}

std::vector<SmaInverterDevice *> SmaBluetoothHub::get_devices_() const {
  if (device_mutex_) xSemaphoreTake(device_mutex_, portMAX_DELAY);
  auto devices = devices_;
  if (device_mutex_) xSemaphoreGive(device_mutex_);
  return devices;
}

// ============================================================
//  BT stack initialization
// ============================================================

bool SmaBluetoothHub::init_bt_stack() {
  rx_stream_buf_ = xStreamBufferCreate(4096, 1);
  bt_event_group_ = xEventGroupCreate();
  spp_mutex_ = xSemaphoreCreateMutex();
  if (!rx_stream_buf_ || !bt_event_group_ || !spp_mutex_) {
    ESP_LOGE(TAG, "Failed to create FreeRTOS primitives");
    return false;
  }

  // Release BLE memory — we only need Classic BT
  esp_err_t ret = esp_bt_controller_mem_release(ESP_BT_MODE_BLE);
  if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
    ESP_LOGW(TAG, "mem_release BLE: %s", esp_err_to_name(ret));
  }

  esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
  ret = esp_bt_controller_init(&bt_cfg);
  if (ret != ESP_OK) { ESP_LOGE(TAG, "controller_init: %s", esp_err_to_name(ret)); return false; }

  ret = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT);
  if (ret != ESP_OK) { ESP_LOGE(TAG, "controller_enable: %s", esp_err_to_name(ret)); return false; }

  ret = esp_bluedroid_init();
  if (ret != ESP_OK) { ESP_LOGE(TAG, "bluedroid_init: %s", esp_err_to_name(ret)); return false; }

  ret = esp_bluedroid_enable();
  if (ret != ESP_OK) { ESP_LOGE(TAG, "bluedroid_enable: %s", esp_err_to_name(ret)); return false; }

  ret = esp_bt_gap_register_callback(gap_callback);
  if (ret != ESP_OK) { ESP_LOGE(TAG, "gap_register: %s", esp_err_to_name(ret)); return false; }

  ret = esp_spp_register_callback(spp_callback);
  if (ret != ESP_OK) { ESP_LOGE(TAG, "spp_register: %s", esp_err_to_name(ret)); return false; }

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
  esp_spp_cfg_t spp_cfg = {
      .mode = ESP_SPP_MODE_CB,
      .enable_l2cap_ertm = true,
      .tx_buffer_size = 0,
  };
  ret = esp_spp_enhanced_init(&spp_cfg);
#else
  ret = esp_spp_init(ESP_SPP_MODE_CB);
#endif
  if (ret != ESP_OK) { ESP_LOGE(TAG, "spp_init: %s", esp_err_to_name(ret)); return false; }

  const char pin[] = "0000";
  esp_bt_gap_set_device_name("ESP32toSMA");
  esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_FIXED, 4, (uint8_t *)pin);
  esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);

  return true;
}

// ============================================================
//  Static BT callbacks
// ============================================================

void SmaBluetoothHub::spp_callback(esp_spp_cb_event_t event, esp_spp_cb_param_t *param) {
  auto *self = instance_;
  if (!self) return;

  switch (event) {
    case ESP_SPP_INIT_EVT:
      ESP_LOGD(TAG, "SPP_INIT_EVT status=%d", param->init.status);
      if (param->init.status == ESP_SPP_SUCCESS)
        xEventGroupSetBits(self->bt_event_group_, BT_EVT_SPP_INIT);
      break;

    case ESP_SPP_DISCOVERY_COMP_EVT: {
      xSemaphoreTake(self->spp_mutex_, portMAX_DELAY);
      if (!self->spp_session_.finish_discovery()) {
        xSemaphoreGive(self->spp_mutex_);
        break;
      }
      if (param->disc_comp.status == ESP_SPP_SUCCESS && param->disc_comp.scn_num > 0) {
        self->discovered_scn_ = param->disc_comp.scn[0];
        ESP_LOGD(TAG, "SPP discovery: SCN=%d", self->discovered_scn_);
      } else {
        self->discovered_scn_ = 1;  // fallback
        ESP_LOGW(TAG, "SPP discovery failed, using SCN=1");
      }
      xEventGroupSetBits(self->bt_event_group_, BT_EVT_DISC_DONE);
      xSemaphoreGive(self->spp_mutex_);
      break;
    }

    case ESP_SPP_CL_INIT_EVT:
      xSemaphoreTake(self->spp_mutex_, portMAX_DELAY);
      if (self->spp_session_.client_initialized(
              param->cl_init.status == ESP_SPP_SUCCESS, param->cl_init.handle)) {
        xEventGroupSetBits(self->bt_event_group_, BT_EVT_DISCONNECTED);
      }
      xSemaphoreGive(self->spp_mutex_);
      break;

    case ESP_SPP_OPEN_EVT: {
      xSemaphoreTake(self->spp_mutex_, portMAX_DELAY);
      bool accepted = self->spp_session_.finish_open(
          param->open.status == ESP_SPP_SUCCESS, param->open.rem_bda, self->should_stop());
      if (accepted) {
        self->spp_handle_ = param->open.handle;
        self->bt_connected_ = true;
        xEventGroupSetBits(self->bt_event_group_, BT_EVT_CONNECTED);
      } else {
        xEventGroupSetBits(self->bt_event_group_, BT_EVT_DISCONNECTED);
      }
      xSemaphoreGive(self->spp_mutex_);
      if (!accepted && param->open.status == ESP_SPP_SUCCESS)
        esp_spp_disconnect(param->open.handle);
      break;
    }

    case ESP_SPP_CLOSE_EVT:
      xSemaphoreTake(self->spp_mutex_, portMAX_DELAY);
      if (self->spp_session_.close_pending(param->close.handle))
        xEventGroupSetBits(self->bt_event_group_, BT_EVT_DISCONNECTED);
      if (param->close.handle == self->spp_handle_) {
        self->bt_connected_ = false;
        self->spp_handle_ = 0;
        xEventGroupSetBits(self->bt_event_group_, BT_EVT_DISCONNECTED);
      }
      xSemaphoreGive(self->spp_mutex_);
      break;

    case ESP_SPP_DATA_IND_EVT:
      if (self->bt_connected_ && param->data_ind.handle == self->spp_handle_ &&
          param->data_ind.len > 0 && self->rx_stream_buf_) {
        size_t written = xStreamBufferSend(self->rx_stream_buf_, param->data_ind.data,
                                           param->data_ind.len, 0);
        if (written != param->data_ind.len) {
          self->bt_connected_ = false;
          esp_spp_disconnect(param->data_ind.handle);
          xEventGroupSetBits(self->bt_event_group_, BT_EVT_DISCONNECTED);
        }
      }
      break;

    default:
      break;
  }
}

void SmaBluetoothHub::gap_callback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param) {
  auto *self = instance_;
  if (!self) return;

  switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT: {
      // Device discovered during GAP inquiry
      DiscoveredDevice dev;
      memcpy(dev.mac, param->disc_res.bda, 6);

      // Extract device name from properties
      for (int i = 0; i < param->disc_res.num_prop; i++) {
        if (param->disc_res.prop[i].type == ESP_BT_GAP_DEV_PROP_BDNAME) {
          const char *name = (const char *)param->disc_res.prop[i].val;
          int len = param->disc_res.prop[i].len;
          dev.name = std::string(name, len);
          break;
        }
      }

      // Filter: only accept devices with "SMA" prefix
      if (dev.name.size() >= 3 &&
          (dev.name[0] == 'S' || dev.name[0] == 's') &&
          (dev.name[1] == 'M' || dev.name[1] == 'm') &&
          (dev.name[2] == 'A' || dev.name[2] == 'a')) {
        ESP_LOGD(TAG, "Discovered SMA device: %s [%02X:%02X:%02X:%02X:%02X:%02X]",
                 dev.name.c_str(),
                 dev.mac[0], dev.mac[1], dev.mac[2],
                 dev.mac[3], dev.mac[4], dev.mac[5]);
        xSemaphoreTake(self->device_mutex_, portMAX_DELAY);
        self->discovered_.push_back(dev);
        xSemaphoreGive(self->device_mutex_);
      }
      break;
    }

    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
      if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
        ESP_LOGD(TAG, "GAP discovery completed");
        self->discovery_complete_ = true;
      }
      break;

    case ESP_BT_GAP_AUTH_CMPL_EVT:
      if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
        ESP_LOGD(TAG, "BT auth success: %s", param->auth_cmpl.device_name);
      } else {
        ESP_LOGW(TAG, "BT auth failed: status=%d", param->auth_cmpl.stat);
      }
      break;

    case ESP_BT_GAP_PIN_REQ_EVT: {
      esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
      esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin);
      break;
    }

    default:
      break;
  }
}

// ============================================================
//  BT I/O methods (called from device protocol methods)
// ============================================================

void SmaBluetoothHub::bt_send_packet(uint8_t *data, uint16_t len) {
  if (should_stop() || !bt_connected_ || spp_handle_ == 0) {
    ESP_LOGW(TAG, "bt_send_packet: not connected");
    return;
  }
  esp_err_t err = esp_spp_write((uint32_t)spp_handle_, len, data);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "esp_spp_write: %s", esp_err_to_name(err));
  }
}

uint8_t SmaBluetoothHub::bt_get_byte(uint32_t timeout_ms) {
  uint8_t byte = 0;
  TickType_t start = xTaskGetTickCount();
  TickType_t timeout = pdMS_TO_TICKS(timeout_ms);
  while (!should_stop() && bt_connected_) {
    TickType_t elapsed = xTaskGetTickCount() - start;
    if (elapsed >= timeout) break;
    TickType_t wait = std::min(timeout - elapsed, pdMS_TO_TICKS(100));
    if (xStreamBufferReceive(rx_stream_buf_, &byte, 1, wait) == 1) {
      read_timeout_ = false;
      return byte;
    }
  }
  read_timeout_ = true;
  return 0;
}

void SmaBluetoothHub::bt_flush_rx() {
  if (!rx_stream_buf_) return;
  uint8_t tmp[64];
  for (size_t discarded = 0; discarded < 4096 &&
       xStreamBufferReceive(rx_stream_buf_, tmp, sizeof(tmp), 0) > 0; discarded += sizeof(tmp)) {
    // discard
  }
}

// ============================================================
//  SPP connection management
// ============================================================

bool SmaBluetoothHub::history_pending_() const {
#ifdef USE_SMA_HISTORY_SERVER
  return history_sock_.load() >= 0;
#else
  return false;
#endif
}

bool SmaBluetoothHub::idle_wait_(uint32_t delay_ms) const {
  const TickType_t start = xTaskGetTickCount();
  const TickType_t duration = pdMS_TO_TICKS(delay_ms);
  while (!should_stop() && !history_pending_()) {
    TickType_t elapsed = xTaskGetTickCount() - start;
    if (elapsed >= duration) return true;
    vTaskDelay(std::min(duration - elapsed, std::max<TickType_t>(1, pdMS_TO_TICKS(100))));
  }
  return !should_stop();
}

bool SmaBluetoothHub::wait_or_stop(uint32_t delay_ms) const {
  const TickType_t start = xTaskGetTickCount();
  const TickType_t duration = pdMS_TO_TICKS(delay_ms);
  while (!should_stop()) {
    TickType_t elapsed = xTaskGetTickCount() - start;
    if (elapsed >= duration) return true;
    vTaskDelay(std::min(duration - elapsed, std::max<TickType_t>(1, pdMS_TO_TICKS(100))));
  }
  return false;
}

EventBits_t SmaBluetoothHub::wait_bt_event_(EventBits_t events, uint32_t timeout_ms) {
  const TickType_t start = xTaskGetTickCount();
  const TickType_t timeout = pdMS_TO_TICKS(timeout_ms);
  while (!should_stop()) {
    TickType_t elapsed = xTaskGetTickCount() - start;
    if (elapsed >= timeout) break;
    EventBits_t bits = xEventGroupWaitBits(bt_event_group_, events, pdFALSE, pdFALSE,
        std::min(timeout - elapsed, std::max<TickType_t>(1, pdMS_TO_TICKS(100))));
    if (bits & events) return bits;
  }
  return 0;
}

bool SmaBluetoothHub::spp_connect(const uint8_t mac[6]) {
  // Retry the entire SPP connect sequence (discovery + connect) once on failure.
  // Some inverters need a second attempt after the BT link warms up.
  for (int attempt = 0; attempt < 2; attempt++) {
    if (should_stop()) return false;
    if (attempt > 0) {
      ESP_LOGD(TAG, "SPP connect retry (attempt %d)", attempt + 1);
      // Tear down any partial connection (ACL link may exist even without SPP handle)
      spp_disconnect_full(mac);
      if (!wait_or_stop(3000)) return false;
    }

    xSemaphoreTake(spp_mutex_, portMAX_DELAY);
    bool started = !should_stop() && spp_session_.begin_discovery(mac);
    xEventGroupClearBits(bt_event_group_, BT_EVT_DISC_DONE | BT_EVT_CONNECTED | BT_EVT_DISCONNECTED);
    xSemaphoreGive(spp_mutex_);
    if (!started) {
      ESP_LOGD(TAG, "Waiting for previous SPP request to finish");
      return false;
    }
    bt_flush_rx();

    // Phase 1: SPP service discovery
    ESP_LOGD(TAG, "SPP discovery for %02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    esp_err_t err = esp_spp_start_discovery((uint8_t *)mac);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "spp_start_discovery: %s", esp_err_to_name(err));
      xSemaphoreTake(spp_mutex_, portMAX_DELAY);
      spp_session_.finish_discovery();
      xSemaphoreGive(spp_mutex_);
      continue;
    }

    EventBits_t bits = wait_bt_event_(BT_EVT_DISC_DONE, 20000);
    if (!(bits & BT_EVT_DISC_DONE)) {
      spp_disconnect();
      return false;
    }

    // Phase 2: SPP connect
    ESP_LOGD(TAG, "SPP connecting, SCN=%d", discovered_scn_);
    xSemaphoreTake(spp_mutex_, portMAX_DELAY);
    started = !should_stop() && spp_session_.begin_open();
    xEventGroupClearBits(bt_event_group_, BT_EVT_CONNECTED | BT_EVT_DISCONNECTED);
    xSemaphoreGive(spp_mutex_);
    if (!started) {
      spp_disconnect();
      return false;
    }

    err = esp_spp_connect(ESP_SPP_SEC_AUTHENTICATE, ESP_SPP_ROLE_MASTER,
                           discovered_scn_, (uint8_t *)mac);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "spp_connect: %s", esp_err_to_name(err));
      xSemaphoreTake(spp_mutex_, portMAX_DELAY);
      spp_session_.finish_open(false, mac, true);
      xSemaphoreGive(spp_mutex_);
      continue;
    }

    bits = wait_bt_event_(BT_EVT_CONNECTED | BT_EVT_DISCONNECTED, 30000);
    if (!(bits & BT_EVT_CONNECTED) || !bt_connected_ || spp_handle_ == 0 || should_stop()) {
      spp_disconnect();
      if (!(bits & BT_EVT_DISCONNECTED) || should_stop()) return false;
      continue;
    }

    ESP_LOGD(TAG, "SPP connected");
    return true;
  }

  spp_disconnect();
  return false;
}

void SmaBluetoothHub::spp_disconnect() {
  xSemaphoreTake(spp_mutex_, portMAX_DELAY);
  spp_session_.cancel();
  bt_connected_ = false;
  uint32_t handle = spp_handle_;
  xSemaphoreGive(spp_mutex_);
  if (handle != 0) {
    xEventGroupClearBits(bt_event_group_, BT_EVT_DISCONNECTED);
    esp_spp_disconnect(handle);
    // Wait briefly for disconnect event
    xEventGroupWaitBits(bt_event_group_, BT_EVT_DISCONNECTED,
                         pdFALSE, pdFALSE, pdMS_TO_TICKS(3000));
    // Always clear the handle — if the callback didn't arrive in time the
    // handle is stale and must not be used for the next connection attempt.
    xSemaphoreTake(spp_mutex_, portMAX_DELAY);
    if (spp_handle_ == handle) spp_handle_ = 0;
    xSemaphoreGive(spp_mutex_);
  }
  bt_connected_ = false;
}

void SmaBluetoothHub::spp_disconnect_full(const uint8_t mac[6]) {
  // First try graceful SPP disconnect
  spp_disconnect();

  // Also tear down the underlying ACL link — a failed SPP connect can leave
  // a stale HCI connection (spp_handle_==0 but ACL link still up), which
  // causes HCI command timeouts on subsequent discovery attempts.
  esp_err_t err = esp_bt_gap_remove_bond_device((uint8_t *)mac);
  if (err == ESP_OK) {
    ESP_LOGD(TAG, "Removed bond for clean reconnect");
  }
  // Small delay for the HCI disconnect to propagate
  wait_or_stop(500);
}

// ============================================================
//  Discovery
// ============================================================

void SmaBluetoothHub::run_discovery_scan() {
  xSemaphoreTake(device_mutex_, portMAX_DELAY);
  discovered_.clear();
  xSemaphoreGive(device_mutex_);
  discovery_complete_ = false;

  ESP_LOGD(TAG, "Starting GAP discovery scan...");
  esp_err_t err = esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 10, 0);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "gap_start_discovery: %s", esp_err_to_name(err));
    return;
  }

  // Wait for discovery to complete (max ~13s)
  uint32_t start = xTaskGetTickCount();
  while (!discovery_complete_ && !should_stop()) {
    vTaskDelay(pdMS_TO_TICKS(500));
    if ((xTaskGetTickCount() - start) > pdMS_TO_TICKS(20000)) {
      ESP_LOGD(TAG, "GAP discovery timeout, cancelling");
      esp_bt_gap_cancel_discovery();
      break;
    }
  }
  if (!discovery_complete_) {
    esp_bt_gap_cancel_discovery();
    return;
  }

  // Process discovered devices
  xSemaphoreTake(device_mutex_, portMAX_DELAY);
  auto discovered = discovered_;
  xSemaphoreGive(device_mutex_);
  for (const auto &disc : discovered) {
    // Check configured inverters list
    if (!inverter_configs_.empty() && !is_configured(disc.mac)) {
      ESP_LOGD(TAG, "Skipping %s (not in inverters list)", disc.name.c_str());
      continue;
    }

    // Check if already registered
    if (find_device_by_mac(disc.mac) != nullptr) {
      ESP_LOGD(TAG, "Device %s already registered", disc.name.c_str());
      continue;
    }

    // Create new device
    auto *dev = create_discovered_device(disc.mac, disc.name);
    if (dev) {
      ESP_LOGD(TAG, "Auto-registered device: %s", disc.name.c_str());
    }
  }
}

bool SmaBluetoothHub::is_configured(const uint8_t mac[6]) const {
  for (const auto &entry : inverter_configs_) {
    if (memcmp(entry.mac, mac, 6) == 0) return true;
  }
  return false;
}

const InverterConfig *SmaBluetoothHub::find_inverter_config(const uint8_t mac[6]) const {
  for (const auto &entry : inverter_configs_) {
    if (memcmp(entry.mac, mac, 6) == 0) return &entry;
  }
  return nullptr;
}

SmaInverterDevice *SmaBluetoothHub::find_device_by_mac(const uint8_t mac[6]) const {
  for (auto *dev : get_devices_()) {
    if (memcmp(dev->bt_address(), mac, 6) == 0) return dev;
  }
  return nullptr;
}

SmaInverterDevice *SmaBluetoothHub::create_discovered_device(const uint8_t mac[6],
                                                               const std::string &bt_name) {
  if (get_devices_().size() >= max_devices_) {
    ESP_LOGW(TAG, "Discovery reached max_devices=%u", (unsigned)max_devices_);
    return nullptr;
  }
  auto *dev = new SmaInverterDevice();

  char mac_str[18];
  snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  dev->set_mac_address(std::string(mac_str));

  // Check inverter configs for per-inverter settings
  const auto *cfg = find_inverter_config(mac);
  if (cfg) {
    if (!cfg->password.empty()) {
      dev->set_password(cfg->password);
    }
    if (!cfg->name.empty()) {
      dev->set_name_prefix(cfg->name);
    }
  }

  // If no name prefix set from user config, leave it empty.
  // poll() will use serial number once it's known.

  register_device(dev);
  return dev;
}

void SmaBluetoothHub::trigger_discovery() {
  discovery_requested_ = true;
}

void SmaBluetoothHub::erase_nvs_cache() {
  nvs_handle_t handle;
  if (nvs_open("sma_bt", NVS_READWRITE, &handle) == ESP_OK) {
    nvs_erase_all(handle);
    nvs_commit(handle);
    nvs_close(handle);
    ESP_LOGW(TAG, "NVS cache erased — will rediscover on next cycle");
  }
}

// ============================================================
//  Night mode (simplified — based on time of day)
// ============================================================

bool SmaBluetoothHub::is_nighttime() const {
  time_t now = time(nullptr);
  if (now < MIN_VALID_TIME) return false;  // time not yet synced, don't sleep

  struct tm local_tm;
  localtime_r(&now, &local_tm);
  int hour = local_tm.tm_hour;
  // Consider night from 22:00 to 05:00
  return (hour >= 22 || hour < 5);
}

// ============================================================
//  FreeRTOS BT task
// ============================================================

void SmaBluetoothHub::bt_task_entry(void *param) {
  auto *self = static_cast<SmaBluetoothHub *>(param);
  self->bt_task_loop();
}

void SmaBluetoothHub::bt_task_loop() {
  static const char *TTAG = "sma_bt_task";

  ESP_LOGD(TTAG, "BT task started, waiting for SPP init...");

  // Wait for SPP stack ready
  EventBits_t bits = xEventGroupWaitBits(bt_event_group_, BT_EVT_SPP_INIT,
                                          pdFALSE, pdFALSE, pdMS_TO_TICKS(15000));
  if (!(bits & BT_EVT_SPP_INIT)) {
    ESP_LOGE(TTAG, "Timeout waiting for SPP init");
    task_error_ = true;
    bt_task_handle_ = nullptr;
    vTaskDelete(nullptr);
    return;
  }

  ESP_LOGI(TTAG, "SPP ready, starting poll loop");
  uint32_t last_discovery_ms = 0;
  bool nvs_passwords_saved = false;

  while (!stop_task_) {
#ifdef USE_SMA_HISTORY_SERVER
    // On-demand archive export (requests are refused while paused)
    if (history_pending_()) {
      run_history_request_();
      continue;
    }
#endif

    // External pause gate (see set_paused())
    if (paused_) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    // Night mode check
    if (is_nighttime()) {
      ESP_LOGD(TTAG, "Night mode, sleeping 60 s");
      idle_wait_(60 * 1000);
      continue;
    }

    // Run discovery periodically if enabled
    bool requested = discovery_requested_.exchange(false);
    if (discovery_enabled_ || requested) {
      uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
      if (requested || last_discovery_ms == 0 || (now_ms - last_discovery_ms) > 5 * 60 * 1000) {
        run_discovery_scan();
        last_discovery_ms = now_ms;
      }
    }

    // No devices? Wait and retry
    auto devices = get_devices_();
    if (devices.empty()) {
      ESP_LOGD(TTAG, "No devices registered, waiting 30s...");
      idle_wait_(30000);
      continue;
    }

    // Poll each device sequentially
    bool any_polled = false;
    for (auto *device : devices) {
      if (stop_task_ || paused_ || history_pending_()) break;

      // Check if it's time to poll this device
      uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
      if (device->last_poll_ms() != 0 &&
          (now_ms - device->last_poll_ms()) < device->update_interval_ms()) {
        continue;
      }

      // Exponential backoff on errors
      if (device->consecutive_errors() >= 3) {
        uint32_t backoff = std::min(device->consecutive_errors(), uint32_t(10)) * 30000;
        if (device->last_poll_ms() != 0 &&
            (now_ms - device->last_poll_ms()) < backoff) {
          continue;
        }
      }

      ESP_LOGD(TTAG, "Polling %s...", device->mac_string().c_str());

      bool ok = device->poll(this);
      // An intentional pause/shutdown is not an inverter failure.
      if (should_stop()) break;
      device->set_last_poll_ms(xTaskGetTickCount() * portTICK_PERIOD_MS);

      if (ok) {
        device->reset_errors();
        ESP_LOGD(TTAG, "Poll OK for %s", device->mac_string().c_str());
      } else {
        device->increment_errors();
        // Require >= 3 consecutive failed polls before zeroing out power readings
        // so transient RF interference or packet collisions do not drop power to 0 W.
        if (device->consecutive_errors() >= 3) {
          device->publish_unavailable();
        }
        if (device->consecutive_errors() <= 3) {
          ESP_LOGD(TTAG, "Poll failed for %s (errors: %u)",
                   device->mac_string().c_str(), device->consecutive_errors());
        } else {
          ESP_LOGW(TTAG, "Poll failed for %s (errors: %u)",
                   device->mac_string().c_str(), device->consecutive_errors());
        }

      }

      any_polled = true;

      // Inter-inverter delay
      if (!stop_task_) {
        wait_or_stop(inter_inverter_delay_ms_);
      }
    }

    // Signal main loop that one full pass through all devices is done.
    // Never schedule the discovery reboot while a user has paused polling.
    if (any_polled && !should_stop()) {
      // Save working passwords to NVS after first successful cycle
      if (!nvs_passwords_saved || reboot_pending_) {
        save_cached_inverters_();
        nvs_passwords_saved = true;
      }
      poll_cycle_complete_ = true;
    }

    if (!any_polled) {
      // All devices recently polled; sleep until next one is due
      idle_wait_(5000);
    }
  }

  ESP_LOGI(TTAG, "BT task stopping");
  bt_task_handle_ = nullptr;
  vTaskDelete(nullptr);
}

// ============================================================
//  NVS cache — persist discovered inverter MACs across reboots
// ============================================================

static const char *NVS_NAMESPACE = "sma_bt";
static const char *NVS_KEY_COUNT = "inv_count";
// Keys: "inv_mac_0", "inv_mac_1", ... store MAC strings
// Keys: "inv_name_0", "inv_name_1", ... store name prefixes
// Keys: "inv_pw_0", "inv_pw_1", ... store working passwords

// Case-insensitive MAC string comparison
bool SmaBluetoothHub::same_mac_(const std::string &a, const std::string &b) {
  return a.size() == b.size() && strcasecmp(a.c_str(), b.c_str()) == 0;
}

void SmaBluetoothHub::save_cached_inverters_() {
  if (!discovery_enabled_) return;  // Cache only serves discovery mode
  nvs_handle_t handle;
  esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "NVS open failed: %s", esp_err_to_name(err));
    return;
  }

  // Deduplicate entries by MAC to ensure one entry per unique inverter
  std::vector<SmaInverterDevice *> unique;
  for (auto *dev : get_devices_()) {
    bool dup = false;
    for (auto *u : unique) {
      if (same_mac_(u->mac_string(), dev->mac_string())) { dup = true; break; }
    }
    if (!dup && unique.size() < 255) unique.push_back(dev);
  }

  uint8_t count = (uint8_t) unique.size();
  nvs_set_u8(handle, NVS_KEY_COUNT, count);

  for (uint8_t i = 0; i < count; i++) {
    char key_mac[16];
    snprintf(key_mac, sizeof(key_mac), "inv_mac_%u", i);
    nvs_set_str(handle, key_mac, unique[i]->mac_string().c_str());

    // Save working password if known
    char key_pw[16];
    snprintf(key_pw, sizeof(key_pw), "inv_pw_%u", i);
    if (unique[i]->has_password()) {
      nvs_set_str(handle, key_pw, unique[i]->password());
    } else {
      nvs_erase_key(handle, key_pw);
    }
  }

  nvs_commit(handle);
  nvs_close(handle);
  ESP_LOGD(TAG, "Cached %u inverter(s) to NVS", count);
}

void SmaBluetoothHub::restore_cached_inverters_() {
  nvs_handle_t handle;
  esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
  if (err != ESP_OK) {
    ESP_LOGI(TAG, "NVS open for read failed: %s (first boot?)", esp_err_to_name(err));
    return;
  }

  uint8_t count = 0;
  if (nvs_get_u8(handle, NVS_KEY_COUNT, &count) != ESP_OK || count == 0) {
    ESP_LOGI(TAG, "NVS: no cached inverter count (first boot)");
    nvs_close(handle);
    return;
  }

  ESP_LOGD(TAG, "NVS: found %u cached inverter(s)", count);

  for (uint8_t i = 0; i < count && cached_inverter_configs_.size() < max_devices_; i++) {
    char key_mac[16];
    snprintf(key_mac, sizeof(key_mac), "inv_mac_%u", i);

    char mac_buf[20] = {0};
    size_t mac_len = sizeof(mac_buf);

    esp_err_t mac_err = nvs_get_str(handle, key_mac, mac_buf, &mac_len);

    bool dup = false;
    if (mac_err == ESP_OK) {
      for (const auto &c : cached_inverter_configs_) {
        if (same_mac_(c.mac_string, mac_buf)) { dup = true; break; }
      }
    }
    if (mac_err == ESP_OK && dup) {
      ESP_LOGD(TAG, "  Skipping duplicate cached inverter[%u]: %s", i, mac_buf);
    } else if (mac_err == ESP_OK) {
      InverterConfig cfg;
      cfg.mac_string = mac_buf;
      cfg.parse_mac_from_string();

      // Restore working password if saved
      char key_pw[16];
      snprintf(key_pw, sizeof(key_pw), "inv_pw_%u", i);
      char pw_buf[16] = {0};
      size_t pw_len = sizeof(pw_buf);
      if (nvs_get_str(handle, key_pw, pw_buf, &pw_len) == ESP_OK && pw_buf[0] != '\0') {
        cfg.password = pw_buf;
        cfg.password_from_cache = true;
        ESP_LOGD(TAG, "  Restored password for inverter[%u]", i);
      }

      cached_inverter_configs_.push_back(cfg);
      ESP_LOGD(TAG, "  Restored cached inverter[%u]: %s", i, mac_buf);
    } else {
      ESP_LOGW(TAG, "  NVS read failed for inverter[%u]: %s", i,
               esp_err_to_name(mac_err));
    }
  }

  nvs_close(handle);
}

// ============================================================
//  Pre-create devices + sensors during setup()
// ============================================================

void SmaBluetoothHub::pre_create_devices_() {
  // Devices registered by the sensor: platform already have YAML-configured
  // sensors; mark auto-sensors as created so the first poll does not create
  // duplicates or trigger an unnecessary reboot.
  for (auto *dev : devices_) dev->skip_auto_sensors();

  // Merge configured inverters and cached (discovered) inverters.
  // Configured entries take priority; cached ones fill in the rest.
  std::vector<InverterConfig *> to_create;

  ESP_LOGD(TAG, "pre_create_devices_: %d configured, %d cached",
           (int)inverter_configs_.size(), (int)cached_inverter_configs_.size());

  for (auto &cfg : inverter_configs_) {
    to_create.push_back(&cfg);
  }

  for (auto &cached : cached_inverter_configs_) {
    // Skip if already in configured list
    bool already = false;
    for (const auto &cfg : inverter_configs_) {
      if (same_mac_(cfg.mac_string, cached.mac_string)) {
        already = true;
        break;
      }
    }
    // Also check against devices registered directly by sensor: platform
    for (const auto *dev : devices_) {
      if (same_mac_(dev->mac_string(), cached.mac_string)) { already = true; break; }
    }
    for (const auto *q : to_create) {
      if (same_mac_(q->mac_string, cached.mac_string)) { already = true; break; }
    }
    if (!already) {
      to_create.push_back(&cached);
    }
  }

  ESP_LOGD(TAG, "pre_create_devices_: will create %d device(s)", (int)to_create.size());

  for (auto *cfg : to_create) {
    if (find_device_by_mac(cfg->mac) != nullptr) continue;
    if (get_devices_().size() >= max_devices_) {
      ESP_LOGW(TAG, "Configured/cached inverters exceed max_devices=%u", (unsigned)max_devices_);
      break;
    }
    // Create the device
    auto *dev = new SmaInverterDevice();
    dev->set_mac_address(cfg->mac_string);
    if (!cfg->password.empty()) {
      if (cfg->password_from_cache) dev->set_working_password(cfg->password);
      else dev->set_password(cfg->password);
    }
    if (!cfg->name.empty()) dev->set_name_prefix(cfg->name);

    // Build device name: user-configured name > MAC (always stable)
    std::string prefix;
    if (!cfg->name.empty()) {
      prefix = cfg->name;
    } else {
      // MAC without colons for clean entity IDs
      std::string mac_clean = cfg->mac_string;
      mac_clean.erase(std::remove(mac_clean.begin(), mac_clean.end(), ':'), mac_clean.end());
      prefix = "SMA " + mac_clean;
    }
    dev->create_auto_sensors(prefix);

    register_device(dev);
    ESP_LOGI(TAG, "Pre-created device + sensors: '%s' (%s)",
             prefix.c_str(), cfg->mac_string.c_str());
  }
}


#ifdef USE_SMA_HISTORY_SERVER
// ============================================================
//  Archive export over HTTP (history_server)
// ============================================================
//
// A small socket server on its own task. It parses the request, sends the
// HTTP + CSV header and hands the request to the BT task, which pauses
// polling, streams the rows straight to the socket and then resumes. Only one
// request is served at a time.

static const char *const HISTORY_USAGE =
    "SMA Bluetooth archive export\r\n"
    "\r\n"
    "GET /history?days=N|all[&mac=AA:BB:CC:DD:EE:FF]     5-minute data, N = 1..180 (all = 120)\r\n"
    "GET /history?from=EPOCH[&to=EPOCH][&mac=...]         5-minute data for a window\r\n"
    "GET /history?type=daily[&years=N|all][&mac=...]      daily lifetime totals (default: 4 years)\r\n"
    "GET /history?type=daily&start_year=YYYY[&mac=...]\r\n"
    "GET /history?type=events[&from=EPOCH][&to=EPOCH][&mac=...]  user event log (default: 400 days)\r\n"
    "\r\n"
    "from/to are epoch seconds in the inverter's clock. Lines starting with # are status comments.\r\n";

bool SmaBluetoothHub::send_all(int sock, const char *data, size_t len) {
  while (len > 0) {
    int n = send(sock, data, len, 0);
    if (n <= 0) return false;
    data += n;
    len -= (size_t) n;
  }
  return true;
}

static void send_text_response(int sock, const char *status, const char *body) {
  char hdr[160];
  int len = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %s\r\nContent-Type: text/plain; charset=utf-8\r\nConnection: close\r\n\r\n", status);
  SmaBluetoothHub::send_all(sock, hdr, len);
  SmaBluetoothHub::send_all(sock, body, strlen(body));
}

void SmaBluetoothHub::history_server_task_(void *param) {
  auto *hub = static_cast<SmaBluetoothHub *>(param);
  int server_sock = -1;
  while (!hub->stop_task_) {
    server_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (server_sock >= 0) {
      int opt = 1;
      setsockopt(server_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
      struct sockaddr_in addr {};
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_ANY);
      addr.sin_port = htons(hub->history_port_);
      if (bind(server_sock, (struct sockaddr *) &addr, sizeof(addr)) == 0 && listen(server_sock, 2) == 0) break;
      close(server_sock);
      server_sock = -1;
    }
    ESP_LOGW(TAG, "Archive export: cannot listen on port %u, retrying", hub->history_port_);
    vTaskDelay(pdMS_TO_TICKS(5000));
  }
  if (server_sock >= 0) ESP_LOGI(TAG, "Archive export listening on port %u", hub->history_port_);

  while (!hub->stop_task_ && server_sock >= 0) {
    int client = accept(server_sock, nullptr, nullptr);
    if (client < 0) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    hub->serve_history_client_(client);
  }
  if (server_sock >= 0) close(server_sock);
  hub->history_task_handle_ = nullptr;
  vTaskDelete(nullptr);
}

void SmaBluetoothHub::serve_history_client_(int sock) {
  struct timeval tv {};
  tv.tv_sec = 15;
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  // Only the request line matters; read up to the end of the headers
  char buf[512];
  size_t total = 0;
  while (total < sizeof(buf) - 1) {
    int n = recv(sock, buf + total, sizeof(buf) - 1 - total, 0);
    if (n <= 0) break;
    total += (size_t) n;
    buf[total] = '\0';
    if (strstr(buf, "\r\n\r\n") != nullptr) break;
  }
  buf[total] = '\0';

  if (total > 0) {
    time_t now = time(nullptr);
    struct tm tm_now {};
    localtime_r(&now, &tm_now);
    HistoryRequest req;

    if (!parse_history_request(buf, now, tm_now.tm_year + 1900, req)) {
      bool root = strncmp(buf, "GET / ", 6) == 0;
      send_text_response(sock, root ? "200 OK" : "404 Not Found", HISTORY_USAGE);
    } else if (now < MIN_VALID_TIME) {
      send_text_response(sock, "503 Service Unavailable", "ESP clock not synchronized yet\r\n");
    } else if (should_stop()) {
      send_text_response(sock, "503 Service Unavailable", "Polling is paused, try again later\r\n");
    } else {
      const char *filename = "sma_history_spot.csv";
      const char *columns = "timestamp,datetime,inverter_mac,total_kwh,power_w";
      if (req.kind == HistoryKind::DAILY_TOTALS) {
        filename = "sma_history_daily.csv";
        columns = "timestamp,date,inverter_mac,total_kwh,day_kwh";
      } else if (req.kind == HistoryKind::EVENTS) {
        filename = "sma_events.csv";
        columns = "timestamp,datetime,inverter_mac,entry_id,event_code,flags,category,type,group,tag,description";
      }
      char hdr[384];
      int len = snprintf(hdr, sizeof(hdr),
                         "HTTP/1.1 200 OK\r\nContent-Type: text/csv; charset=utf-8\r\n"
                         "Content-Disposition: attachment; filename=\"%s\"\r\nConnection: close\r\n\r\n%s\r\n",
                         filename, columns);
      if (send_all(sock, hdr, len)) {
        history_req_ = req;
        xSemaphoreTake(history_done_sem_, 0);
        history_sock_.store(sock);
        // The BT task streams the rows; wait until it is done with the socket
        while (xSemaphoreTake(history_done_sem_, pdMS_TO_TICKS(1000)) != pdTRUE) {
          if (stop_task_) return;  // shutting down: the BT task may still hold the socket
        }
      }
    }
  }

  // Send FIN, drain unread bytes so close() doesn't reset the connection
  shutdown(sock, SHUT_WR);
  char drain[64];
  while (recv(sock, drain, sizeof(drain), MSG_DONTWAIT) > 0) {
  }
  close(sock);
}

void SmaBluetoothHub::run_history_request_() {
  const int sock = history_sock_.load();
  const HistoryRequest req = history_req_;
  ESP_LOGI(TAG, "Archive export started (type %u)", (unsigned) req.kind);

  size_t matched = 0;
  for (auto *device : get_devices_()) {
    if (should_stop()) break;
    if (req.mac[0] != '\0' && !same_mac_(req.mac, device->mac_string())) continue;
    if (matched++ > 0 && !wait_or_stop(inter_inverter_delay_ms_)) break;

    bool client_ok = true;
    switch (req.kind) {
      case HistoryKind::SPOT_5MIN:
        client_ok = device->stream_spot_history(this, sock, req.from, req.to);
        break;
      case HistoryKind::DAILY_TOTALS:
        client_ok = device->stream_daily_history(this, sock, req.start_year, req.end_year);
        break;
      case HistoryKind::EVENTS:
        client_ok = device->stream_event_log(this, sock, req.from, req.to);
        break;
      default:
        break;
    }
    if (!client_ok) break;  // client closed the connection
  }

  if (matched == 0) {
    static const char MSG[] = "# no matching inverter\r\n";
    send_all(sock, MSG, sizeof(MSG) - 1);
  } else if (should_stop()) {
    static const char MSG[] = "# aborted: polling paused or shutting down\r\n";
    send_all(sock, MSG, sizeof(MSG) - 1);
  }

  history_sock_.store(-1);
  xSemaphoreGive(history_done_sem_);
  ESP_LOGI(TAG, "Archive export finished");
}
#endif  // USE_SMA_HISTORY_SERVER

}  // namespace sma_bluetooth
}  // namespace esphome
