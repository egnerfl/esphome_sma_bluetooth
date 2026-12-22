/* MIT License — based on work by Lupo135, darrylb123, keerekeerweere */

#include "esp_mac.h"
#include "sma_inverter_device.h"
#include "sma_bluetooth_hub.h"
#include "esphome/core/defines.h"
#include "esphome/core/application.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

#include <algorithm>
#include <ctime>

namespace esphome {
namespace sma_bluetooth {

static const char *const TAG = "sma_bluetooth.device";

// ============================================================
//  Configuration
// ============================================================

void SmaInverterDevice::set_mac_address(const std::string &mac) {
  mac_string_ = mac;
  sscanf(mac.c_str(), "%2hhx:%2hhx:%2hhx:%2hhx:%2hhx:%2hhx",
         &bt_address_[0], &bt_address_[1], &bt_address_[2],
         &bt_address_[3], &bt_address_[4], &bt_address_[5]);
  // SMA protocol uses reversed byte order
  for (int i = 0; i < 6; i++)
    inv_data_.btAddress[i] = bt_address_[5 - i];
}

void SmaInverterDevice::set_password(const std::string &pw) {
  memset(password_, 0, sizeof(password_));
  strncpy(password_, pw.c_str(), 12);
  password_set_ = !pw.empty();
  configured_password_ = true;
}

void SmaInverterDevice::set_working_password(const std::string &pw) {
  memset(password_, 0, sizeof(password_));
  strncpy(password_, pw.c_str(), 12);
  password_set_ = !pw.empty();
  configured_password_ = false;
  ESP_LOGI(TAG, "[%s] Working password cached", mac_string_.c_str());
}

// ============================================================
//  Main poll cycle: connect → init → logon → query → disconnect
// ============================================================

bool SmaInverterDevice::poll(SmaBluetoothHub *hub) {
  if (data_mutex_ == nullptr) return false;
  if (hub->should_stop()) return false;
  inv_data_.data_received = 0;
  if (!connect_and_logon_(hub)) return false;

  E_RC rc = E_OK;

  // Query once-types (TypeLabel, SoftwareVersion)
  for (int i = 0; i < NUM_ONCE_TYPES; i++) {
    get_inverter_data(hub, ONCE_QUERY_TYPES[i]);
    if (!hub->wait_or_stop(hub->query_delay_ms())) {
      hub->spp_disconnect();
      return false;
    }
  }

  // BT signal strength
  get_bt_signal_strength(hub);

  // Reset the power values handle_missing_values() may derive from V x A.
  // Inverters without the per-phase AC / DC power records (SB 2100TL:
  // 0x4640 and 0x251E answer 0x0015) otherwise keep the first derived value
  // forever, because the fallback only fires while the field is still 0.
  inv_data_.Pac1 = inv_data_.Pac2 = inv_data_.Pac3 = 0;
  inv_data_.Pdc1 = inv_data_.Pdc2 = 0;
  disp_data_.Pac1 = disp_data_.Pac2 = disp_data_.Pac3 = 0.0f;
  disp_data_.Pdc1 = disp_data_.Pdc2 = 0.0f;

  // Query fast types (power, voltage, energy, frequency)
  int fast_failures = 0;
  for (int i = 0; i < NUM_FAST_TYPES; i++) {
    rc = get_inverter_data(hub, FAST_QUERY_TYPES[i]);
    if (rc != E_OK) {
      fast_failures++;
      ESP_LOGD(TAG, "[%s] Fast query %d failed: %d", mac_string_.c_str(),
               FAST_QUERY_TYPES[i], rc);
    }
    if (!hub->wait_or_stop(hub->query_delay_ms())) {
      hub->spp_disconnect();
      return false;
    }
  }

  // Query slow types (status, relay, temp)
  int slow_failures = 0;
  for (int i = 0; i < NUM_SLOW_TYPES; i++) {
    rc = get_inverter_data(hub, SLOW_QUERY_TYPES[i]);
    if (rc != E_OK) {
      slow_failures++;
      ESP_LOGD(TAG, "[%s] Slow query %d failed: %d", mac_string_.c_str(),
               SLOW_QUERY_TYPES[i], rc);
    }
    if (!hub->wait_or_stop(hub->query_delay_ms())) {
      hub->spp_disconnect();
      return false;
    }
  }

  // Set the inverter clock once per day (only once SNTP time is valid)
  time_t now = time(nullptr);
  if (now > MIN_VALID_TIME) {
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    uint8_t today = tm_now.tm_mday;
    if (today != last_time_sync_day_) {
      if (sync_inverter_time(hub)) last_time_sync_day_ = today;
      if (!hub->wait_or_stop(hub->query_delay_ms())) {
        hub->spp_disconnect();
        return false;
      }
    }
  }

  // Newest event-log entry: every 4th cycle, or every cycle while a fault is active
  if (++event_query_counter_ >= 4 || inv_data_.FaultActive) {
    event_query_counter_ = 0;
    query_latest_events(hub);
    if (!hub->wait_or_stop(hub->query_delay_ms())) {
      hub->spp_disconnect();
      return false;
    }
  }

  // Compute derived values
  handle_missing_values();

  // Disconnect
  logoff(hub);
  hub->spp_disconnect();

  // If ALL queries failed, report failure so the hub's backoff logic kicks in
  // rather than publishing stale data.
  int total_queries = NUM_FAST_TYPES + NUM_SLOW_TYPES;
  int total_failures = fast_failures + slow_failures;
  if (total_failures >= total_queries) {
    ESP_LOGW(TAG, "[%s] All %d queries failed — session stuck",
             mac_string_.c_str(), total_queries);
    return false;
  }

  // Signal main loop
  queue_sample_();
  return true;
}

// ============================================================
//  Session setup: SPP connect, init, logon
// ============================================================

bool SmaInverterDevice::connect_and_logon_(SmaBluetoothHub *hub) {
  // Connect
  if (!hub->spp_connect(bt_address_)) {
    return false;
  }

  pkt_id_ = 1;

  // Initialize SMA connection (retry once on failure — some inverters
  // drop the BT connection during the init handshake intermittently)
  E_RC rc = initialize_connection(hub);
  if (rc != E_OK) {
    ESP_LOGD(TAG, "[%s] init failed: %d, retrying...", mac_string_.c_str(), rc);
    hub->spp_disconnect();
    if (!hub->wait_or_stop(3000)) return false;
    if (!hub->spp_connect(bt_address_)) return false;
    pkt_id_ = 1;
    rc = initialize_connection(hub);
    if (rc != E_OK) {
      ESP_LOGE(TAG, "[%s] init failed after retry: %d", mac_string_.c_str(), rc);
      hub->spp_disconnect();
      return false;
    }
  }

  // Logon — try passwords
  bool logged_on = false;
  if (password_set_) {
    // Use specific/cached password
    rc = logon(hub, password_, USERGROUP);
    if (rc == E_OK) {
      logged_on = true;
    } else if (configured_password_ || rc != E_INVPASSW) {
      // Do not clear configured password on transient logon failure,
      // and do not fall back to default passwords ("0000"/"1111") which locks out the inverter.
      ESP_LOGW(TAG, "[%s] Configured password logon failed (rc=%d) - preserving password", mac_string_.c_str(), rc);
      hub->spp_disconnect();
      return false;
    } else {
      ESP_LOGW(TAG, "[%s] Cached password rejected, clearing cache", mac_string_.c_str());
      password_set_ = false;
      password_[0] = '\0';
      // Reconnect needed after failed logon attempt
      hub->spp_disconnect();
      if (!hub->wait_or_stop(3000)) return false;
      if (!hub->spp_connect(bt_address_)) return false;
      pkt_id_ = 1;
      rc = initialize_connection(hub);
      if (rc != E_OK) {
        hub->spp_disconnect();
        return false;
      }
    }
  }

  if (!logged_on) {
    // Try default passwords from hub config
    for (const auto &pw : hub->get_passwords()) {
      rc = logon(hub, pw.c_str(), USERGROUP);
      if (rc == E_OK) {
        set_working_password(pw);
        logged_on = true;
        break;
      }
      if (rc != E_INVPASSW) {
        hub->spp_disconnect();
        return false;
      }
      ESP_LOGD(TAG, "[%s] Password rejected, trying next...", mac_string_.c_str());
      // Reconnect needed after failed logon
      hub->spp_disconnect();
      if (!hub->wait_or_stop(3000)) return false;
      if (!hub->spp_connect(bt_address_)) return false;
      pkt_id_ = 1;
      rc = initialize_connection(hub);
      if (rc != E_OK) {
        hub->spp_disconnect();
        return false;
      }
    }
  }

  if (!logged_on) {
    ESP_LOGE(TAG, "[%s] All passwords failed", mac_string_.c_str());
    hub->spp_disconnect();
    return false;
  }
  return true;
}

// ============================================================
//  SMA protocol: initialize connection
// ============================================================

// Sender address for write_packet_header(), straight from the chip (BT MAC),
// stored LSB first as expected on the wire.
void SmaInverterDevice::load_local_bt_address_() {
  uint8_t mac[6];
  if (esp_read_mac(mac, ESP_MAC_BT) == ESP_OK) {
    for (int i = 0; i < 6; i++) esp_bt_address_[i] = mac[5 - i];
  }
}

E_RC SmaInverterDevice::initialize_connection(SmaBluetoothHub *hub) {
  ESP_LOGD(TAG, "[%s] Initializing SMA connection", mac_string_.c_str());
  load_local_bt_address_();

  // Step 1: Receive packet → extract NetID
  if (get_packet(hub, inv_data_.btAddress, 2) != E_OK || pkt_buf_pos_ < 23) {
    ESP_LOGD(TAG, "[%s] Init step 1 failed (no announcement)", mac_string_.c_str());
    return E_INIT;
  }
  inv_data_.NetID = pkt_buf_[22];
  ESP_LOGD(TAG, "[%s] NetID=0x%02X", mac_string_.c_str(), inv_data_.NetID);

  // Check connection still alive before sending
  if (!hub->is_bt_connected()) {
    ESP_LOGD(TAG, "[%s] Connection lost after step 1", mac_string_.c_str());
    return E_INIT;
  }

  // Step 2: Send NetID config
  write_packet_header(pkt_buf_, 0x02, inv_data_.btAddress);
  write_32(pkt_buf_, 0x00700400);
  write_byte(pkt_buf_, inv_data_.NetID);
  write_32(pkt_buf_, 0);
  write_32(pkt_buf_, 1);
  write_packet_length(pkt_buf_);
  hub->bt_send_packet(pkt_buf_, pkt_buf_pos_);

  // Step 3: Receive response → extract ESP BT address
  if (get_packet(hub, inv_data_.btAddress, 5) != E_OK || pkt_buf_pos_ < 32) {
    ESP_LOGD(TAG, "[%s] Init step 3 failed (no NetID response)", mac_string_.c_str());
    return E_INIT;
  }
  // Verify that the echoed address matches our hardware address.
  // Copying it blindly can poison every later session if a foreign packet
  // or misaligned read occurs.
  if (memcmp(esp_bt_address_, pkt_buf_ + 26, 6) != 0) {
    ESP_LOGW(TAG, "[%s] NetID response echoes %02X:%02X:%02X:%02X:%02X:%02X, not our "
             "address -- reply for another BT master or misaligned read, retrying", mac_string_.c_str(),
             pkt_buf_[31], pkt_buf_[30], pkt_buf_[29], pkt_buf_[28], pkt_buf_[27], pkt_buf_[26]);
    return E_INIT;
  }
  ESP_LOGD(TAG, "[%s] ESP BT addr: %02X:%02X:%02X:%02X:%02X:%02X",
           mac_string_.c_str(),
           esp_bt_address_[5], esp_bt_address_[4], esp_bt_address_[3],
           esp_bt_address_[2], esp_bt_address_[1], esp_bt_address_[0]);

  // Step 4: Query inverter identity
  pkt_id_ = (pkt_id_ + 1) & 0x7FFF;
  write_packet_header(pkt_buf_, 0x01, FFS_6);
  write_packet(pkt_buf_, 0x09, 0xA0, 0, 0xFFFF, 0xFFFFFFFF);
  write_32(pkt_buf_, 0x00000200);
  write_32(pkt_buf_, 0);
  write_32(pkt_buf_, 0);
  write_packet_trailer(pkt_buf_);
  write_packet_length(pkt_buf_);
  hub->bt_send_packet(pkt_buf_, pkt_buf_pos_);

  if (get_packet(hub, inv_data_.btAddress, 1) != E_OK) return E_INIT;
  if (pkt_buf_pos_ < 64 || !validate_checksum()) return E_CHKSUM;

  inv_data_.Serial = get_u32(pkt_buf_ + 57);
  ESP_LOGD(TAG, "[%s] Serial: %lu", mac_string_.c_str(), (unsigned long)inv_data_.Serial);

  return E_OK;
}

// ============================================================
//  SMA protocol: logon
// ============================================================

E_RC SmaInverterDevice::logon(SmaBluetoothHub *hub, const char *password, uint8_t user) {
  uint8_t pw[12];
  uint8_t enc_char = (user == UG_USER) ? 0x88 : 0xBB;

  uint8_t idx;
  for (idx = 0; password[idx] != 0 && idx < 12; idx++)
    pw[idx] = password[idx] + enc_char;
  for (; idx < 12; idx++)
    pw[idx] = enc_char;

  pkt_id_ = (pkt_id_ + 1) & 0x7FFF;
  time_t now = time(nullptr);

  write_packet_header(pkt_buf_, 0x01, FFS_6);
  write_packet(pkt_buf_, 0x0E, 0xA0, 0x0100, 0xFFFF, 0xFFFFFFFF);
  write_32(pkt_buf_, 0xFFFD040C);
  write_32(pkt_buf_, user);
  write_32(pkt_buf_, 0x00000384);
  write_32(pkt_buf_, (uint32_t)now);
  write_32(pkt_buf_, 0);
  write_array(pkt_buf_, pw, sizeof(pw));
  write_packet_trailer(pkt_buf_);
  write_packet_length(pkt_buf_);
  hub->bt_send_packet(pkt_buf_, pkt_buf_pos_);

  E_RC rc = get_packet(hub, FFS_6, 1);
  if (rc != E_OK) return rc;
  if (pkt_buf_pos_ < 48 || !validate_checksum()) return E_CHKSUM;

  uint16_t rcv_pkt_id = get_u16(pkt_buf_ + 27) & 0x7FFF;
  if (pkt_id_ == rcv_pkt_id && get_u32(pkt_buf_ + 41) == (uint32_t)now) {
    inv_data_.SUSyID = get_u16(pkt_buf_ + 15);
    inv_data_.Serial = get_u32(pkt_buf_ + 17);

    // Check status word — 0x0015 means "not authenticated" (wrong password / access level)
    uint16_t status = get_u16(pkt_buf_ + 23);
    if (status != 0) {
      ESP_LOGW(TAG, "[%s] Logon rejected: status=0x%04X (SUSyID=0x%02X Serial=%lu)",
               mac_string_.c_str(), status, inv_data_.SUSyID, (unsigned long)inv_data_.Serial);
      return status == 0x0100 ? E_INVPASSW : E_INVRESP;
    }

    ESP_LOGD(TAG, "[%s] Logon OK (SUSyID=0x%02X Serial=%lu)",
             mac_string_.c_str(), inv_data_.SUSyID, (unsigned long)inv_data_.Serial);
    return E_OK;
  }

  ESP_LOGD(TAG, "[%s] Logon response mismatch", mac_string_.c_str());
  return E_INVRESP;
}

// ============================================================
//  SMA protocol: inverter clock (read, and set when it drifted)
// ============================================================

bool SmaInverterDevice::sync_inverter_time(SmaBluetoothHub *hub) {
  time_t hosttime = time(nullptr);
  if (hosttime < MIN_VALID_TIME) return false;

  do {
    pkt_id_ = (pkt_id_ + 1) & 0x7FFF;
    write_packet_header(pkt_buf_, 0x01, FFS_6);
    write_packet(pkt_buf_, 0x10, 0xA0, 0, 0xFFFF, 0xFFFFFFFF);
    write_32(pkt_buf_, 0xF000020A);
    write_32(pkt_buf_, 0x00236D00);
    write_32(pkt_buf_, 0x00236D00);
    write_32(pkt_buf_, 0x00236D00);
    write_32(pkt_buf_, 0);
    write_32(pkt_buf_, 0);
    write_32(pkt_buf_, 0);
    write_32(pkt_buf_, 0);
    write_32(pkt_buf_, 1);
    write_32(pkt_buf_, 1);
    write_packet_trailer(pkt_buf_);
    write_packet_length(pkt_buf_);
  } while (!is_crc_valid(pkt_buf_[pkt_buf_pos_ - 3], pkt_buf_[pkt_buf_pos_ - 2]));

  hub->bt_send_packet(pkt_buf_, pkt_buf_pos_);

  E_RC rc = get_packet(hub, inv_data_.btAddress, 1);
  if (rc != E_OK || pkt_buf_pos_ < 68 || !validate_checksum()) {
    ESP_LOGD(TAG, "[%s] Time query failed: rc=%d", mac_string_.c_str(), rc);
    return false;
  }

  time_t inv_time = (time_t) get_u32(pkt_buf_ + 45);
  uint32_t tz = get_u32(pkt_buf_ + 57) & 0xFFFFFFFE;
  uint32_t dst = get_u32(pkt_buf_ + 57) & 0x00000001;
  uint32_t timeset_count = get_u32(pkt_buf_ + 61);

  time_t diff = inv_time - hosttime;
  ESP_LOGD(TAG, "[%s] Inverter time: %ld, host: %ld (diff: %ld s, tz=%d, dst=%u)", mac_string_.c_str(),
           (long) inv_time, (long) hosttime, (long) diff, (int) (int32_t) tz, (unsigned) dst);

  // An inverter whose RTC lost power reports 0x88888888 (SMA NaN) as time zone; writing that
  // back makes it ignore the whole set-time request, so fall back to the ESP's local offset.
  int32_t tz_s = (int32_t) tz;
  if (tz == 0x88888888 || tz_s < -12 * 3600 || tz_s > 14 * 3600) {
    struct tm tm_utc, tm_loc;
    gmtime_r(&hosttime, &tm_utc);
    localtime_r(&hosttime, &tm_loc);
    tm_utc.tm_isdst = tm_loc.tm_isdst;
    time_t offset = mktime(&tm_loc) - mktime(&tm_utc);
    // standard-time offset with dst=0, which is what working units of the same series report
    tz = (uint32_t) (int32_t) (offset - (tm_loc.tm_isdst > 0 ? 3600 : 0)) & 0xFFFFFFFE;
    dst = 0;
    ESP_LOGW(TAG, "[%s] Inverter time zone invalid, using tz=%d dst=%u", mac_string_.c_str(),
             (int) (int32_t) tz, (unsigned) dst);
  }

  // A difference of more than a year is normally a bad read and is skipped, unless the inverter
  // clock was obviously reset (before 2020): then it is always wrong and must be corrected.
  bool rtc_reset = inv_time < 1577836800;  // 2020-01-01
  time_t abs_diff = diff < 0 ? -diff : diff;
  if (abs_diff > 60 && (abs_diff < 86400 * 365 || rtc_reset)) {
    ESP_LOGI(TAG, "[%s] Setting inverter clock (off by %ld s)", mac_string_.c_str(), (long) diff);
    do {
      pkt_id_ = (pkt_id_ + 1) & 0x7FFF;
      write_packet_header(pkt_buf_, 0x01, FFS_6);
      write_packet(pkt_buf_, 0x10, 0xA0, 0, 0xFFFF, 0xFFFFFFFF);
      write_32(pkt_buf_, 0xF000020A);
      write_32(pkt_buf_, 0x00236D00);
      write_32(pkt_buf_, 0x00236D00);
      write_32(pkt_buf_, 0x00236D00);
      hosttime = time(nullptr);
      write_32(pkt_buf_, (uint32_t) hosttime);
      write_32(pkt_buf_, (uint32_t) hosttime);
      write_32(pkt_buf_, (uint32_t) hosttime);
      write_32(pkt_buf_, tz | dst);
      write_32(pkt_buf_, timeset_count + 1);
      write_32(pkt_buf_, 1);
      write_packet_trailer(pkt_buf_);
      write_packet_length(pkt_buf_);
    } while (!is_crc_valid(pkt_buf_[pkt_buf_pos_ - 3], pkt_buf_[pkt_buf_pos_ - 2]));

    hub->bt_send_packet(pkt_buf_, pkt_buf_pos_);
  }
  return true;
}

// ============================================================
//  SMA protocol: newest entry of the user event log (last 7 days)
// ============================================================

bool SmaInverterDevice::query_latest_events(SmaBluetoothHub *hub) {
  time_t now = time(nullptr);
  if (now < MIN_VALID_TIME) return false;

  time_t start_time = now - 7 * 86400;
  time_t end_time = now + 86400;

  do {
    pkt_id_ = (pkt_id_ + 1) & 0x7FFF;
    write_packet_header(pkt_buf_, 0x01, inv_data_.btAddress);
    write_packet(pkt_buf_, 0x09, 0xE0, 0, inv_data_.SUSyID, inv_data_.Serial);
    write_32(pkt_buf_, 0x70100200);  // UG_USER ArchiveEventData
    write_32(pkt_buf_, (uint32_t) start_time);
    write_32(pkt_buf_, (uint32_t) end_time);
    write_packet_trailer(pkt_buf_);
    write_packet_length(pkt_buf_);
  } while (!is_crc_valid(pkt_buf_[pkt_buf_pos_ - 3], pkt_buf_[pkt_buf_pos_ - 2]));

  hub->bt_send_packet(pkt_buf_, pkt_buf_pos_);

  uint16_t pkt_count = 0;
  int32_t newest_ts = 0;
  uint16_t newest_code = 0;
  uint16_t newest_flags = 0;
  bool found_event = false;
  int stale = 0;

  do {
    E_RC rc = get_packet(hub, inv_data_.btAddress, 1);
    if (rc != E_OK || pkt_buf_pos_ < 44 || !validate_checksum()) {
      ESP_LOGD(TAG, "[%s] Event query failed: rc=%d", mac_string_.c_str(), rc);
      return false;
    }
    // A late answer to an earlier request can arrive first: skip it
    if ((get_u16(pkt_buf_ + 27) & 0x7FFF) != pkt_id_) {
      if (++stale > 5) return false;
      pkt_count = 1;
      continue;
    }
    pkt_count = get_u16(pkt_buf_ + 25);

    for (size_t x = 41; x + sizeof(SmaEventData) <= pkt_buf_pos_ - 3; x += sizeof(SmaEventData)) {
      SmaEventData ev;
      memcpy(&ev, pkt_buf_ + x, sizeof(ev));
      if (ev.date_time != 0 && ev.date_time >= newest_ts) {
        newest_ts = ev.date_time;
        newest_code = ev.event_code;
        newest_flags = ev.event_flags;
        found_event = true;
      }
    }
  } while (pkt_count > 0);

  if (found_event) {
    inv_data_.LastEventCode = newest_code;
    inv_data_.LastEventStr = lookup_event_code(newest_code, event_category(newest_flags));
    inv_data_.FaultActive = event_is_active_fault(newest_flags);
    ESP_LOGD(TAG, "[%s] Latest event: %u (%s), flags=0x%04X, fault_active=%d", mac_string_.c_str(),
             newest_code, inv_data_.LastEventStr.c_str(), newest_flags, inv_data_.FaultActive);
  }
  return true;
}

// ============================================================
//  SMA protocol: logoff
// ============================================================

void SmaInverterDevice::logoff(SmaBluetoothHub *hub) {
  pkt_id_ = (pkt_id_ + 1) & 0x7FFF;
  write_packet_header(pkt_buf_, 0x01, FFS_6);
  write_packet(pkt_buf_, 0x08, 0xA0, 0x0300, 0xFFFF, 0xFFFFFFFF);
  write_32(pkt_buf_, 0xFFFD010E);
  write_32(pkt_buf_, 0xFFFFFFFF);
  write_packet_trailer(pkt_buf_);
  write_packet_length(pkt_buf_);
  hub->bt_send_packet(pkt_buf_, pkt_buf_pos_);
}

// ============================================================
//  SMA protocol: data query dispatcher
// ============================================================

E_RC SmaInverterDevice::get_inverter_data(SmaBluetoothHub *hub, getInverterDataType type) {
  if (hub->should_stop() || !hub->is_bt_connected()) return E_NODATA;
  uint32_t command, first, last;

  switch (type) {
    case EnergyProduction:
      command = 0x54000200; first = 0x00260100; last = 0x002622FF; break;
    case SpotDCPower:
      command = 0x53800200; first = 0x00251E00; last = 0x00251EFF; break;
    case SpotDCVoltage:
      command = 0x53800200; first = 0x00451F00; last = 0x004521FF; break;
    case SpotACPower:
      command = 0x51000200; first = 0x00464000; last = 0x004642FF; break;
    case SpotACVoltage:
      command = 0x51000200; first = 0x00464800; last = 0x004655FF; break;
    case SpotGridFrequency:
      command = 0x51000200; first = 0x00465700; last = 0x004657FF; break;
    case SpotACTotalPower:
      command = 0x51000200; first = 0x00263F00; last = 0x00263FFF; break;
    case TypeLabel:
      command = 0x58000200; first = 0x00821E00; last = 0x008220FF; break;
    case SoftwareVersion:
      command = 0x58000200; first = 0x00823400; last = 0x008234FF; break;
    case DeviceStatus:
      command = 0x51800200; first = 0x00214800; last = 0x002148FF; break;
    case GridRelayStatus:
      command = 0x51800200; first = 0x00416400; last = 0x004164FF; break;
    case OperationTime:
      command = 0x54000200; first = 0x00462E00; last = 0x00462FFF; break;
    case InverterTemp:
      command = 0x52000200; first = 0x00237700; last = 0x002377FF; break;
    case MeteringGridMsTotW:
      command = 0x51000200; first = 0x00463600; last = 0x004637FF; break;
    case SpotRiso:  // IsolationFltA (0x254E) + IsolationLeakRis (0x254F)
      command = 0x51000200; first = 0x00254E00; last = 0x00254FFF; break;
    case GridStandard:
      command = 0x51000200; first = 0x00671E00; last = 0x00671EFF; break;
    default:
      return E_BADARG;
  }

  E_RC last_rc = E_NODATA;
  for (uint8_t retries = 0; retries < 2; retries++) {
    if (hub->should_stop() || !hub->is_bt_connected()) return E_NODATA;
    last_rc = get_inverter_data_cfl(hub, command, first, last);
    if (last_rc == E_OK) return last_rc;
    if (retries == 0) {
      ESP_LOGD(TAG, "[%s] Query retry (inner rc=%d)", mac_string_.c_str(), last_rc);
    }
  }
  return last_rc;
}

// ============================================================
//  SMA protocol: low-level data query
// ============================================================

E_RC SmaInverterDevice::get_inverter_data_cfl(SmaBluetoothHub *hub, uint32_t command,
                                                uint32_t first, uint32_t last) {
  // Build and send query packet
  do {
    pkt_id_ = (pkt_id_ + 1) & 0x7FFF;
    write_packet_header(pkt_buf_, 0x01, FFS_6);
    write_packet(pkt_buf_, 0x09, 0xA0, 0, inv_data_.SUSyID, inv_data_.Serial);
    write_32(pkt_buf_, command);
    write_32(pkt_buf_, first);
    write_32(pkt_buf_, last);
    write_packet_trailer(pkt_buf_);
    write_packet_length(pkt_buf_);
  } while (!is_crc_valid(pkt_buf_[pkt_buf_pos_ - 3], pkt_buf_[pkt_buf_pos_ - 2]));

  hub->bt_send_packet(pkt_buf_, pkt_buf_pos_);

  // Bound the entire query, including unrelated and multi-packet responses.
  const TickType_t query_start = xTaskGetTickCount();
  // Receive and parse response
  bool valid_pkt_id = false;
  uint8_t outer_attempts = 0;
  static const uint8_t MAX_OUTER_ATTEMPTS = 5;
  do {
    if (++outer_attempts > MAX_OUTER_ATTEMPTS) {
      ESP_LOGW(TAG, "[%s] No valid pkt_id after %u attempts, aborting query",
               mac_string_.c_str(), MAX_OUTER_ATTEMPTS);
      return E_NODATA;
    }

    uint16_t pkt_count = 0;
    uint16_t packets_read = 0;
    do {
      if (++packets_read > 256) return E_INVRESP;
      uint32_t elapsed = (xTaskGetTickCount() - query_start) * portTICK_PERIOD_MS;
      if (hub->should_stop() || elapsed >= 30000) return E_NODATA;
      inv_data_.status = get_packet(hub, inv_data_.btAddress, 0x0001,
                                   std::min(uint32_t(10000), 30000 - elapsed));
      if (inv_data_.status != E_OK) {
        ESP_LOGD(TAG, "[%s] get_packet failed: %d", mac_string_.c_str(), inv_data_.status);
        return inv_data_.status;
      }

      if (pkt_buf_pos_ < 44 || !validate_checksum()) {
        inv_data_.status = E_CHKSUM;
        return inv_data_.status;
      }

      pkt_count = get_u16(pkt_buf_ + 25);
      uint16_t rcv_pkt_id = get_u16(pkt_buf_ + 27) & 0x7FFF;

      if (pkt_id_ != rcv_pkt_id) {
        ESP_LOGD(TAG, "PktID mismatch: exp=0x%04X got=0x%04X", pkt_id_, rcv_pkt_id);
        valid_pkt_id = false;
        // Don't zero pkt_count — keep draining packets from the stream
        // until we see the expected ID or the inner loop naturally exits.
        continue;
      }

      if (get_u16(pkt_buf_ + 15) != inv_data_.SUSyID ||
          get_u32(pkt_buf_ + 17) != inv_data_.Serial) {
        ESP_LOGD(TAG, "Wrong SUSyID/Serial in response");
        valid_pkt_id = false;
        continue;
      }

      valid_pkt_id = true;

      if ((inv_data_.status = (E_RC)get_u16(pkt_buf_ + 23)) != E_OK) return inv_data_.status;

      size_t recordsize = inverter_record_size(pkt_buf_, pkt_buf_pos_);
      if (recordsize == 0) {
        ESP_LOGW(TAG, "Invalid inverter record layout");
        return E_INVRESP;
      }

      // Parse records
      for (size_t ii = 41; ii + recordsize <= pkt_buf_pos_ - 3; ii += recordsize) {

        uint8_t *recptr = pkt_buf_ + ii;
        uint32_t code = get_u32(recptr);
        uint16_t lri = (code & 0x00FFFF00) >> 8;
        uint8_t  data_type = code >> 24;
        time_t   datetime = (time_t)get_u32(recptr + 4);

        value32_ = 0;
        value64_ = 0;
        if (recordsize == 16) {
          uint64_t counter;
          if (!read_counter_record(recptr, recordsize, counter)) continue;
          value64_ = counter;
          ESP_LOGV(TAG, "[%s] rec: code=0x%08X lri=0x%04X dt=%u val64=%llu",
                   mac_string_.c_str(), code, lri, data_type,
                   (unsigned long long)value64_);
        } else if (data_type != DT_STRING && data_type != DT_STATUS) {
          if (recordsize < 20) return E_INVRESP;
          value32_ = get_u32(recptr + 16);
          if (is_NaN(value32_) || is_NaN((uint32_t)value32_)) value32_ = 0;
        }

        switch (lri) {
          case GridMsTotW:
            inv_data_.LastTime = datetime;
            inv_data_.TotalPac = toW(value32_);
            disp_data_.TotalPac = tokW(value32_);
            inv_data_.data_received |= InverterData::DATA_AC_TOTAL;
            break;
          case GridMsWphsA:
            inv_data_.Pac1 = toW(value32_); disp_data_.Pac1 = tokW(value32_);
            inv_data_.data_received |= InverterData::DATA_AC_POWER;
            break;
          case GridMsWphsB:
            inv_data_.Pac2 = toW(value32_); disp_data_.Pac2 = tokW(value32_);
            inv_data_.data_received |= InverterData::DATA_AC_POWER;
            break;
          case GridMsWphsC:
            inv_data_.Pac3 = toW(value32_); disp_data_.Pac3 = tokW(value32_);
            inv_data_.data_received |= InverterData::DATA_AC_POWER;
            break;
          case GridMsPhVphsA:
            inv_data_.Uac1 = value32_; disp_data_.Uac1 = toVolt(value32_);
            inv_data_.data_received |= InverterData::DATA_AC_VOLTAGE;
            break;
          case GridMsPhVphsB:
            inv_data_.Uac2 = value32_; disp_data_.Uac2 = toVolt(value32_);
            inv_data_.data_received |= InverterData::DATA_AC_VOLTAGE;
            break;
          case GridMsPhVphsC:
            inv_data_.Uac3 = value32_; disp_data_.Uac3 = toVolt(value32_);
            inv_data_.data_received |= InverterData::DATA_AC_VOLTAGE;
            break;
          case GridMsAphsA_1:
          case GridMsAphsA:
            inv_data_.Iac1 = value32_; disp_data_.Iac1 = toAmp(value32_);
            inv_data_.data_received |= InverterData::DATA_AC_VOLTAGE;
            break;
          case GridMsAphsB_1:
          case GridMsAphsB:
            inv_data_.Iac2 = value32_; disp_data_.Iac2 = toAmp(value32_);
            inv_data_.data_received |= InverterData::DATA_AC_VOLTAGE;
            break;
          case GridMsAphsC_1:
          case GridMsAphsC:
            inv_data_.Iac3 = value32_; disp_data_.Iac3 = toAmp(value32_);
            inv_data_.data_received |= InverterData::DATA_AC_VOLTAGE;
            break;
          case GridMsHz:
            inv_data_.GridFreq = value32_; disp_data_.GridFreq = toHz(value32_);
            inv_data_.data_received |= InverterData::DATA_FREQUENCY;
            break;
          case DcMsWatt:
            if (mppt_index(code) == 0) { inv_data_.Pdc1 = toW(value32_); disp_data_.Pdc1 = tokW(value32_); }
            else if (mppt_index(code) == 1) { inv_data_.Pdc2 = toW(value32_); disp_data_.Pdc2 = tokW(value32_); }
            inv_data_.data_received |= InverterData::DATA_DC_POWER;
            break;
          case DcMsVol:
            if (mppt_index(code) == 0) { inv_data_.Udc1 = value32_; disp_data_.Udc1 = toVolt(value32_); }
            else if (mppt_index(code) == 1) { inv_data_.Udc2 = value32_; disp_data_.Udc2 = toVolt(value32_); }
            inv_data_.data_received |= InverterData::DATA_DC_VOLTAGE;
            break;
          case DcMsAmp:
            if (mppt_index(code) == 0) { inv_data_.Idc1 = value32_; disp_data_.Idc1 = toAmp(value32_); }
            else if (mppt_index(code) == 1) { inv_data_.Idc2 = value32_; disp_data_.Idc2 = toAmp(value32_); }
            inv_data_.data_received |= InverterData::DATA_DC_VOLTAGE;
            break;
          case MeteringDyWhOut:
          case MeteringTotWhOut:
            if (!update_energy_record(inv_data_, disp_data_, lri, recptr, recordsize)) return E_INVRESP;
            break;
          case MeteringTotOpTms:
            inv_data_.OperationTime = value64_;
            inv_data_.data_received |= InverterData::DATA_OPTIME;
            break;
          case MeteringTotFeedTms:
            inv_data_.FeedInTime = value64_;
            inv_data_.data_received |= InverterData::DATA_OPTIME;
            break;
          case NameplateLocation: {
            inv_data_.WakeupTime = datetime;
            if (recordsize > 8) {
              const char *nameptr = (const char *)recptr + 8;
              size_t max_copy = recordsize - 8;
              if (max_copy > 63) max_copy = 63;
              strncpy(char_buf_, nameptr, max_copy);
              char_buf_[max_copy] = '\0';
              inv_data_.DeviceName = std::string(char_buf_);
            }
            break;
          }
          case NameplatePkgRev:
            if (recordsize < 28) return E_INVRESP;
            get_version(get_u32(recptr + 24), inverter_version_);
            inv_data_.SWVersion = std::string(inverter_version_);
            break;
          case NameplateModel: {
            uint32_t attr = get_attribute(recptr, recordsize) & 0x00FFFFFF;
            inv_data_.DeviceType = attr;
            break;
          }
          case NameplateMainModel: {
            uint32_t attr = get_attribute(recptr, recordsize) & 0x00FFFFFF;
            inv_data_.DeviceClass = attr;
            break;
          }
          case CoolsysTmpNom:
            inv_data_.InvTemp = value32_; disp_data_.InvTemp = toTemp(value32_);
            inv_data_.data_received |= InverterData::DATA_TEMPERATURE;
            break;
          case OperationHealth: {
            uint32_t attr = get_attribute(recptr, recordsize);
            inv_data_.DevStatus = attr;
            inv_data_.data_received |= InverterData::DATA_STATUS;
            break;
          }
          case OperationGriSwStt: {
            uint32_t attr = get_attribute(recptr, recordsize) & 0x00FFFFFF;
            inv_data_.GridRelay = attr;
            inv_data_.data_received |= InverterData::DATA_STATUS;
            break;
          }
          case MeteringGridMsTotWOut_LRI:
            inv_data_.MeteringGridMsTotWOut = value32_; break;
          case MeteringGridMsTotWIn_LRI:
            inv_data_.MeteringGridMsTotWIn = value32_; break;
          case IsolationFltA: {  // residual current, mA; 0 is a real reading, so check NaN on the raw value
            int32_t raw = (int32_t) get_u32(recptr + 16);
            if (!is_NaN(raw) && !is_NaN((uint32_t) raw) && raw >= 0) disp_data_.ResidualCurrent = (float) raw;
            break;
          }
          case IsolationLeakRis:  // insulation resistance, Ohm
            if (value32_ > 0) disp_data_.Riso = (float) value32_ / 1000.0f;
            break;
          case GridGuardCntry:
            inv_data_.GridStandard = get_attribute(recptr, recordsize) & 0x00FFFFFF;
            break;
          default:
            break;
        }
      }  // for records
    } while (pkt_count > 0);
  } while (!valid_pkt_id);

  return inv_data_.status;
}

// ============================================================
//  SMA protocol: packet reception
// ============================================================

E_RC SmaInverterDevice::get_packet(SmaBluetoothHub *hub, const uint8_t exp_addr[6],
                                    int wait4_command, uint32_t timeout_ms) {
  size_t index = 0;
  bool has_l2 = false;
  bool escaped = false;
  pkt_buf_pos_ = 0;
  const TickType_t start = xTaskGetTickCount();
  auto read_byte = [&](uint8_t &value) {
    uint32_t elapsed = (xTaskGetTickCount() - start) * portTICK_PERIOD_MS;
    if (elapsed >= timeout_ms) return false;
    value = hub->bt_get_byte(timeout_ms - elapsed);
    return !hub->bt_read_timeout();
  };

  while (true) {
    size_t length = 0;
    E_RC rc = read_l1_frame(read_byte, rd_buf_, sizeof(rd_buf_), length);
    if (rc != E_OK) {
      hub->bt_flush_rx();
      return rc;
    }
    if (!is_valid_sender(exp_addr, rd_buf_ + 4)) continue;
    if (!has_l2 && length >= sizeof(L1Hdr) + 5 && rd_buf_[18] == 0x7E &&
        get_u32(rd_buf_ + 19) == BTH_L2SIGNATURE) {
      has_l2 = true;
    }
    if (has_l2) {
      rc = append_l2_payload(rd_buf_ + sizeof(L1Hdr), length - sizeof(L1Hdr),
                             pkt_buf_, sizeof(pkt_buf_), index, escaped);
      if (rc != E_OK) {
        hub->bt_flush_rx();
        return rc;
      }
      pkt_buf_pos_ = index;
    } else {
      memcpy(pkt_buf_, rd_buf_, length);
      pkt_buf_pos_ = length;
    }
    if (get_u16(rd_buf_ + 16) == wait4_command || wait4_command == 0xFF)
      return escaped ? E_INVRESP : E_OK;
  }
}

// ============================================================
//  BT signal strength
// ============================================================

bool SmaInverterDevice::get_bt_signal_strength(SmaBluetoothHub *hub) {
  write_packet_header(pkt_buf_, 0x03, inv_data_.btAddress);
  write_byte(pkt_buf_, 0x05);
  write_byte(pkt_buf_, 0x00);
  write_packet_length(pkt_buf_);
  hub->bt_send_packet(pkt_buf_, pkt_buf_pos_);
  if (get_packet(hub, inv_data_.btAddress, 4) != E_OK || pkt_buf_pos_ < 23) return false;
  disp_data_.BTSigStrength = ((float)pkt_buf_[22] * 100.0f / 255.0f);
  return true;
}

// ============================================================
//  Packet building
// ============================================================

void SmaInverterDevice::write_packet_header(uint8_t *buf, uint16_t control,
                                              const uint8_t *dest) {
  pkt_buf_pos_ = 0;
  fcs_checksum_ = 0xFFFF;
  buf[pkt_buf_pos_++] = 0x7E;
  buf[pkt_buf_pos_++] = 0;  // length placeholder
  buf[pkt_buf_pos_++] = 0;
  buf[pkt_buf_pos_++] = 0;  // checksum placeholder
  for (int i = 0; i < 6; i++) buf[pkt_buf_pos_++] = esp_bt_address_[i];
  for (int i = 0; i < 6; i++) buf[pkt_buf_pos_++] = dest[i];
  buf[pkt_buf_pos_++] = (uint8_t)(control & 0xFF);
  buf[pkt_buf_pos_++] = (uint8_t)(control >> 8);
}

void SmaInverterDevice::write_packet(uint8_t *buf, uint8_t longwords, uint8_t ctrl,
                                       uint16_t ctrl2, uint16_t dst_susyid, uint32_t dst_serial) {
  buf[pkt_buf_pos_++] = 0x7E;
  write_32(buf, BTH_L2SIGNATURE);
  write_byte(buf, longwords);
  write_byte(buf, ctrl);
  write_16(buf, dst_susyid);
  write_32(buf, dst_serial);
  write_16(buf, ctrl2);
  write_16(buf, app_susyid_);
  write_32(buf, app_serial_);
  write_16(buf, ctrl2);
  write_16(buf, 0);
  write_16(buf, 0);
  write_16(buf, pkt_id_ | 0x8000);
}

void SmaInverterDevice::write_packet_trailer(uint8_t *buf) {
  fcs_checksum_ ^= 0xFFFF;
  buf[pkt_buf_pos_++] = fcs_checksum_ & 0xFF;
  buf[pkt_buf_pos_++] = (fcs_checksum_ >> 8) & 0xFF;
  buf[pkt_buf_pos_++] = 0x7E;
}

void SmaInverterDevice::write_packet_length(uint8_t *buf) {
  buf[1] = pkt_buf_pos_ & 0xFF;
  buf[2] = (pkt_buf_pos_ >> 8) & 0xFF;
  buf[3] = buf[0] ^ buf[1] ^ buf[2];
}

void SmaInverterDevice::write_byte(uint8_t *buf, uint8_t v) {
  fcs_checksum_ = (fcs_checksum_ >> 8) ^ FCS_TABLE[(fcs_checksum_ ^ v) & 0xFF];
  if (v == 0x7D || v == 0x7E || v == 0x11 || v == 0x12 || v == 0x13) {
    buf[pkt_buf_pos_++] = 0x7D;
    buf[pkt_buf_pos_++] = v ^ 0x20;
  } else {
    buf[pkt_buf_pos_++] = v;
  }
}

void SmaInverterDevice::write_32(uint8_t *buf, uint32_t v) {
  write_byte(buf, (uint8_t)((v >>  0) & 0xFF));
  write_byte(buf, (uint8_t)((v >>  8) & 0xFF));
  write_byte(buf, (uint8_t)((v >> 16) & 0xFF));
  write_byte(buf, (uint8_t)((v >> 24) & 0xFF));
}

void SmaInverterDevice::write_16(uint8_t *buf, uint16_t v) {
  write_byte(buf, (uint8_t)((v >> 0) & 0xFF));
  write_byte(buf, (uint8_t)((v >> 8) & 0xFF));
}

void SmaInverterDevice::write_array(uint8_t *buf, const uint8_t bytes[], int count) {
  for (int i = 0; i < count; i++) write_byte(buf, bytes[i]);
}

// ============================================================
//  Checksum validation
// ============================================================

bool SmaInverterDevice::validate_checksum() {
  if (pkt_buf_pos_ < 4 || pkt_buf_[0] != 0x7E || pkt_buf_[pkt_buf_pos_ - 1] != 0x7E) return false;
  uint16_t fcs = 0xFFFF;
  for (int i = 1; i <= pkt_buf_pos_ - 4; i++) {
    fcs = (fcs >> 8) ^ FCS_TABLE[(fcs ^ pkt_buf_[i]) & 0xFF];
  }
  fcs ^= 0xFFFF;
  if (get_u16(pkt_buf_ + pkt_buf_pos_ - 3) == fcs) return true;
  ESP_LOGD(TAG, "Checksum mismatch: got=0x%04X exp=0x%04X", fcs,
           get_u16(pkt_buf_ + pkt_buf_pos_ - 3));
  return false;
}

bool SmaInverterDevice::is_crc_valid(uint8_t lb, uint8_t hb) const {
  // Check that CRC bytes don't contain escape-sensitive values
  if (lb == 0x7D || lb == 0x7E || lb == 0x11 || lb == 0x12 || lb == 0x13) return false;
  if (hb == 0x7D || hb == 0x7E || hb == 0x11 || hb == 0x12 || hb == 0x13) return false;
  return true;
}

bool SmaInverterDevice::is_valid_sender(const uint8_t exp[6], const uint8_t is[6]) const {
  // Accept broadcast or matching address
  if (memcmp(exp, FFS_6, 6) == 0) return true;
  return memcmp(exp, is, 6) == 0;
}

// ============================================================
//  Missing value calculation (derive power from V*I)
// ============================================================

void SmaInverterDevice::handle_missing_values() {
  auto &d = disp_data_;
  auto &r = inv_data_;

  // DC power: fallback from V × A when SpotDCPower query fails
  if (d.Pdc1 == 0.0f && d.Udc1 != 0.0f && d.Idc1 != 0.0f) {
    d.Pdc1 = d.Udc1 * d.Idc1 / 1000.0f;  // kW
    r.Pdc1 = (int32_t)(d.Udc1 * d.Idc1);  // W
    d.needsMissingValues = true;
  }
  if (d.Pdc2 == 0.0f && d.Udc2 != 0.0f && d.Idc2 != 0.0f) {
    d.Pdc2 = d.Udc2 * d.Idc2 / 1000.0f;
    r.Pdc2 = (int32_t)(d.Udc2 * d.Idc2);
    d.needsMissingValues = true;
  }
  // AC power: fallback from V × A when SpotACPower query fails
  if (d.Pac1 == 0.0f && d.Uac1 != 0.0f && d.Iac1 != 0.0f) {
    d.Pac1 = d.Uac1 * d.Iac1 / 1000.0f;
    r.Pac1 = (int32_t)(d.Uac1 * d.Iac1);
    d.needsMissingValues = true;
  }
  if (d.Pac2 == 0.0f && d.Uac2 != 0.0f && d.Iac2 != 0.0f) {
    d.Pac2 = d.Uac2 * d.Iac2 / 1000.0f;
    r.Pac2 = (int32_t)(d.Uac2 * d.Iac2);
    d.needsMissingValues = true;
  }
  if (d.Pac3 == 0.0f && d.Uac3 != 0.0f && d.Iac3 != 0.0f) {
    d.Pac3 = d.Uac3 * d.Iac3 / 1000.0f;
    r.Pac3 = (int32_t)(d.Uac3 * d.Iac3);
    d.needsMissingValues = true;
  }
}

// ============================================================
//  Sensor publishing (called from main ESPHome loop)
// ============================================================

void SmaInverterDevice::publish_sensor(sensor::Sensor *s, float v) {
  if (s != nullptr && v >= 0.0f) s->publish_state(v);
}

void SmaInverterDevice::publish_sensor(sensor::Sensor *s, uint64_t v) {
  if (s != nullptr) s->publish_state((float)v);
}

#ifdef USE_TEXT_SENSOR
void SmaInverterDevice::publish_sensor(text_sensor::TextSensor *s, const std::string &v) {
  if (s != nullptr && !v.empty()) s->publish_state(v);
}
#endif

#ifdef USE_BINARY_SENSOR
void SmaInverterDevice::publish_sensor(binary_sensor::BinarySensor *s, bool v) {
  if (s != nullptr) s->publish_state(v);
}
#endif

void SmaInverterDevice::queue_sample_() {
  xSemaphoreTake(data_mutex_, portMAX_DELAY);
  sample_data_ = inv_data_;
  sample_display_ = disp_data_;
  if (!auto_sensors_created_ && !inv_data_.DeviceName.empty()) {
    pending_auto_sensor_prefix_ = name_prefix_;
    if (pending_auto_sensor_prefix_.empty()) {
      std::string mac_clean = mac_string_;
      mac_clean.erase(std::remove(mac_clean.begin(), mac_clean.end(), ':'), mac_clean.end());
      pending_auto_sensor_prefix_ = "SMA " + mac_clean;
    }
  }
  data_fresh_ = true;
  unavailable_pending_ = false;
  xSemaphoreGive(data_mutex_);
}

bool SmaInverterDevice::publish_sensors() {
  if (data_mutex_ == nullptr) return false;
  InverterData data;
  DisplayData display;
  std::string prefix;
  xSemaphoreTake(data_mutex_, portMAX_DELAY);
  if (!data_fresh_ && !unavailable_pending_) {
    xSemaphoreGive(data_mutex_);
    return false;
  }
  bool unavailable = unavailable_pending_;
  if (!unavailable) {
    data = sample_data_;
    display = sample_display_;
    prefix.swap(pending_auto_sensor_prefix_);
  }
  data_fresh_ = false;
  unavailable_pending_ = false;
  xSemaphoreGive(data_mutex_);

  if (unavailable) {
    for (auto &phase : phases_) publish_sensor(phase.active_power, 0.0f);
    for (auto &pv : pvs_) publish_sensor(pv.active_power, 0.0f);
    publish_sensor(total_ac_power_, 0.0f);
    publish_sensor(efficiency_sensor_, 0.0f);
    return false;
  }
  bool sensors_created = !prefix.empty() && !auto_sensors_created_;
  if (sensors_created) create_auto_sensors(prefix);
  publish_sample_(data, display);
  return sensors_created;
}

void SmaInverterDevice::publish_sample_(const InverterData &inv_data_, const DisplayData &disp_data_) {

  // Compute EToday from ETotal delta if inverter doesn't report MeteringDyWhOut
  if (inv_data_.has_energy_today) {
    // A native daily zero is valid; use the fallback only if never reported.
    publish_sensor(today_production_, disp_data_.EToday);
  } else if (inv_data_.has_total_energy) {
    // Compute from ETotal baseline — reset at midnight
    time_t now = time(nullptr);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    uint8_t today = (now > MIN_VALID_TIME) ? tm_now.tm_mday : 0;

    if (today > 0 && today != etotal_baseline_day_) {
      etotal_baseline_ = inv_data_.ETotal;
      etotal_baseline_day_ = today;
      ESP_LOGD(TAG, "[%s] EToday baseline reset: ETotal=%llu Wh (day=%u)",
               mac_string_.c_str(), (unsigned long long)etotal_baseline_, today);
    }
    if (etotal_baseline_day_ > 0 && inv_data_.ETotal >= etotal_baseline_) {
      float e_today_kwh = (float)(inv_data_.ETotal - etotal_baseline_) / 1000.0f;
      publish_sensor(today_production_, e_today_kwh);
    }
  }
  if (inv_data_.has_total_energy) publish_sensor(total_energy_production_, disp_data_.ETotal);
  publish_sensor(grid_frequency_sensor_, disp_data_.GridFreq);

  publish_sensor(pvs_[0].voltage, disp_data_.Udc1);
  publish_sensor(pvs_[0].current, disp_data_.Idc1);
  publish_sensor(pvs_[0].active_power, (float)inv_data_.Pdc1);  // W (not kW)

  publish_sensor(pvs_[1].voltage, disp_data_.Udc2);
  publish_sensor(pvs_[1].current, disp_data_.Idc2);
  publish_sensor(pvs_[1].active_power, (float)inv_data_.Pdc2);  // W (not kW)

  publish_sensor(phases_[0].voltage, disp_data_.Uac1);
  publish_sensor(phases_[0].current, disp_data_.Iac1);
  publish_sensor(phases_[0].active_power, (float)inv_data_.Pac1);  // W (not kW)

  publish_sensor(phases_[1].voltage, disp_data_.Uac2);
  publish_sensor(phases_[1].current, disp_data_.Iac2);
  publish_sensor(phases_[1].active_power, (float)inv_data_.Pac2);  // W (not kW)

  publish_sensor(phases_[2].voltage, disp_data_.Uac3);
  publish_sensor(phases_[2].current, disp_data_.Iac3);
  publish_sensor(phases_[2].active_power, (float)inv_data_.Pac3);  // W (not kW)

  // Total AC power: use TotalPac if available, otherwise sum per-phase
  {
    float total_w = (float)inv_data_.TotalPac;
    if (total_w == 0.0f) {
      total_w = (float)(inv_data_.Pac1 + inv_data_.Pac2 + inv_data_.Pac3);
    }
    publish_sensor(total_ac_power_, total_w);
  }

  // Only publish temperature if inverter supports it (non-zero)
  if (disp_data_.InvTemp > 0.0f) {
    publish_sensor(inverter_module_temp_, disp_data_.InvTemp);
  }
  publish_sensor(bt_signal_strength_, disp_data_.BTSigStrength);

  // Publish operation/feed-in time (0 is valid — inverter just started)
  publish_sensor(today_generation_time_, (float)inv_data_.OperationTime / 3600.0f);
  publish_sensor(total_generation_time_, (float)inv_data_.FeedInTime / 3600.0f);
  publish_sensor(wakeup_time_, (uint64_t)inv_data_.WakeupTime);

#ifdef USE_TEXT_SENSOR
  publish_sensor(status_text_sensor_,
                 lookup_status_code(inv_data_.DevStatus));
  publish_sensor(serial_number_, inv_data_.DeviceName);
  publish_sensor(software_version_, inv_data_.SWVersion);
  publish_sensor(device_type_,
                 lookup_status_code(inv_data_.DeviceType));
  publish_sensor(device_class_,
                 lookup_status_code(inv_data_.DeviceClass));
  publish_sensor(inverter_time_sensor_, inv_data_.InverterTimestamp);
  publish_sensor(last_event_sensor_, inv_data_.LastEventStr);
  if (inv_data_.GridStandard > 0) publish_sensor(grid_standard_sensor_, lookup_status_code(inv_data_.GridStandard));
  publish_sensor(mac_address_sensor_, mac_string_);
#endif
#ifdef USE_BINARY_SENSOR
  // Only publish grid connection if relay status was actually returned
  // (code 51 = Closed/connected, 311 = Open/disconnected, 0 = query not supported)
  if (inv_data_.GridRelay != 0) {
    publish_sensor(grid_relay_, inv_data_.GridRelay == 51);
  }
  publish_sensor(inverter_fault_sensor_, inv_data_.FaultActive);
#endif
  publish_sensor(last_event_code_sensor_, (float) inv_data_.LastEventCode);

  {
    float pac = (float) inv_data_.TotalPac;
    if (pac == 0.0f) pac = (float) (inv_data_.Pac1 + inv_data_.Pac2 + inv_data_.Pac3);
    float eta = conversion_efficiency(pac, (float) (inv_data_.Pdc1 + inv_data_.Pdc2));
    if (eta >= 0.0f) publish_sensor(efficiency_sensor_, eta);
  }
  if (disp_data_.Riso > 0.0f) publish_sensor(insulation_resistance_sensor_, disp_data_.Riso);
  if (disp_data_.ResidualCurrent >= 0.0f) publish_sensor(residual_current_sensor_, disp_data_.ResidualCurrent);
}

void SmaInverterDevice::publish_unavailable() {
  if (data_mutex_ == nullptr) return;
  xSemaphoreTake(data_mutex_, portMAX_DELAY);
  data_fresh_ = false;
  unavailable_pending_ = true;
  xSemaphoreGive(data_mutex_);
}

// ============================================================
//  Auto-sensor creation for autodiscovery mode
// ============================================================

void SmaInverterDevice::create_auto_sensors(const std::string &prefix) {
  if (auto_sensors_created_) return;
  auto_sensors_created_ = true;

  ESP_LOGI(TAG, "Creating auto-sensors for '%s'", prefix.c_str());

#ifdef USE_DEVICES
  // Create a sub-device for this inverter so it appears as a separate device in HA
  auto *dev = new Device();
  char *dev_name = strdup(prefix.c_str());
  dev->set_name(dev_name);
  dev->set_device_id(fnv1a_hash(mac_string_));
  App.register_device(dev);
  ha_device_ = dev;
  ESP_LOGI(TAG, "Registered sub-device '%s' (id=0x%08X)", prefix.c_str(), fnv1a_hash(mac_string_));
#endif

  // Pre-compute entity_fields bitfields for each sensor type
  uint32_t voltage_fields = sma_entity_fields(SMA_DC_IDX_VOLTAGE, SMA_UOM_IDX_V, SMA_ICON_IDX_FLASH);
  uint32_t current_fields = sma_entity_fields(SMA_DC_IDX_CURRENT, SMA_UOM_IDX_A, SMA_ICON_IDX_FLASH);
  uint32_t power_fields = sma_entity_fields(SMA_DC_IDX_POWER, SMA_UOM_IDX_W, SMA_ICON_IDX_FLASH);
  uint32_t freq_fields = sma_entity_fields(SMA_DC_IDX_FREQUENCY, SMA_UOM_IDX_HZ, SMA_ICON_IDX_SINE);
  uint32_t energy_fields = sma_entity_fields(SMA_DC_IDX_ENERGY, SMA_UOM_IDX_KWH, SMA_ICON_IDX_SOLAR);
  uint32_t temp_fields = sma_entity_fields(SMA_DC_IDX_TEMPERATURE, SMA_UOM_IDX_C, SMA_ICON_IDX_THERMO);
  uint32_t signal_fields = sma_entity_fields(0, SMA_UOM_IDX_PERCENT, SMA_ICON_IDX_BT);
  uint32_t duration_fields = sma_entity_fields(SMA_DC_IDX_DURATION, SMA_UOM_IDX_H, SMA_ICON_IDX_TIMER);
  // entity_category = 2 (diagnostic) in bits 26-27
  uint32_t diag_fields = sma_entity_fields(0, 0, 0, 2);

  // Helper: create a sensor with metadata
  auto make_sensor = [&](sensor::Sensor **target, const std::string &name,
                         uint32_t fields, sensor::StateClass sc, int8_t decimals) {
    if (*target == nullptr) {
#ifdef USE_DEVICES
      auto *s = new DynamicSensor(name, fields, ha_device_);
#else
      auto *s = new DynamicSensor(name, fields);
#endif
      s->set_state_class(sc);
      s->set_accuracy_decimals(decimals);
      App.register_sensor(s);
      *target = s;
      ESP_LOGD(TAG, "  Sensor '%s' key=0x%08X", name.c_str(), s->get_object_id_hash());
    }
  };

  // AC phase sensors
  for (int i = 0; i < 3; i++) {
    make_sensor(&phases_[i].voltage, "Voltage L" + std::to_string(i + 1),
                voltage_fields, sensor::STATE_CLASS_MEASUREMENT, 1);
    make_sensor(&phases_[i].current, "Current L" + std::to_string(i + 1),
                current_fields, sensor::STATE_CLASS_MEASUREMENT, 2);
    make_sensor(&phases_[i].active_power, "Power L" + std::to_string(i + 1),
                power_fields, sensor::STATE_CLASS_MEASUREMENT, 0);
  }

  // DC PV sensors
  for (int i = 0; i < 2; i++) {
    std::string n = std::to_string(i + 1);
    make_sensor(&pvs_[i].voltage, "DC Voltage MPPT" + n,
                voltage_fields, sensor::STATE_CLASS_MEASUREMENT, 1);
    make_sensor(&pvs_[i].current, "DC Current MPPT" + n,
                current_fields, sensor::STATE_CLASS_MEASUREMENT, 2);
    make_sensor(&pvs_[i].active_power, "DC Power MPPT" + n,
                power_fields, sensor::STATE_CLASS_MEASUREMENT, 0);
  }

  // Scalar sensors
  make_sensor(&total_ac_power_, "Power",
              power_fields, sensor::STATE_CLASS_MEASUREMENT, 0);
  make_sensor(&grid_frequency_sensor_, "Grid Frequency",
              freq_fields, sensor::STATE_CLASS_MEASUREMENT, 2);
  make_sensor(&today_production_, "Energy Today",
              energy_fields, sensor::STATE_CLASS_TOTAL_INCREASING, 2);
  make_sensor(&total_energy_production_, "Total Energy",
              energy_fields, sensor::STATE_CLASS_TOTAL_INCREASING, 1);
  make_sensor(&inverter_module_temp_, "Temperature",
              temp_fields, sensor::STATE_CLASS_MEASUREMENT, 1);
  make_sensor(&bt_signal_strength_, "Signal Strength",
              signal_fields, sensor::STATE_CLASS_MEASUREMENT, 0);
  make_sensor(&today_generation_time_, "Operating Time",
              duration_fields, sensor::STATE_CLASS_TOTAL, 0);
  make_sensor(&total_generation_time_, "Feed-in Time",
              duration_fields, sensor::STATE_CLASS_TOTAL, 0);
  make_sensor(&last_event_code_sensor_, "Last Event Code",
              diag_fields, sensor::STATE_CLASS_NONE, 0);

  // Text sensors (diagnostic category)
#ifdef USE_TEXT_SENSOR
  {
    auto make_ts = [&](text_sensor::TextSensor **target, const std::string &name,
                       uint32_t fields = 0) {
      if (*target == nullptr) {
#ifdef USE_DEVICES
        auto *s = new DynamicTextSensor(name, fields, ha_device_);
#else
        auto *s = new DynamicTextSensor(name, fields);
#endif
        App.register_text_sensor(s);
        *target = s;
        ESP_LOGD(TAG, "  TextSensor '%s' key=0x%08X", name.c_str(), s->get_object_id_hash());
      }
    };
    make_ts(&status_text_sensor_, "Status");
    make_ts(&serial_number_, "Serial Number", diag_fields);
    make_ts(&software_version_, "Firmware Version", diag_fields);
    make_ts(&device_type_, "Device Type", diag_fields);
    make_ts(&device_class_, "Device Class", diag_fields);
    make_ts(&mac_address_sensor_, "MAC Address", diag_fields);
    make_ts(&last_event_sensor_, "Last Event", diag_fields);
  }
#endif

  // Binary sensor (grid relay)
#ifdef USE_BINARY_SENSOR
  if (grid_relay_ == nullptr) {
    uint32_t relay_fields = sma_entity_fields(SMA_DC_IDX_POWER, 0, SMA_ICON_IDX_RELAY);
#ifdef USE_DEVICES
    auto *s = new DynamicBinarySensor("Grid Connection", relay_fields, ha_device_);
#else
    auto *s = new DynamicBinarySensor("Grid Connection", relay_fields);
#endif
    App.register_binary_sensor(s);
    grid_relay_ = s;
    ESP_LOGD(TAG, "  BinarySensor 'Grid Connection' key=0x%08X", s->get_object_id_hash());
  }
  if (inverter_fault_sensor_ == nullptr) {
    uint32_t fault_fields = sma_entity_fields(SMA_DC_IDX_PROBLEM, 0, SMA_ICON_IDX_ALERT, 2);
#ifdef USE_DEVICES
    auto *s = new DynamicBinarySensor("Fault Active", fault_fields, ha_device_);
#else
    auto *s = new DynamicBinarySensor("Fault Active", fault_fields);
#endif
    App.register_binary_sensor(s);
    inverter_fault_sensor_ = s;
    ESP_LOGD(TAG, "  BinarySensor 'Fault Active' key=0x%08X", s->get_object_id_hash());
  }
#endif

  ESP_LOGI(TAG, "Auto-sensors DONE for '%s'. App sensors=%d",
           prefix.c_str(), (int)App.get_sensors().size());
}


#ifdef USE_SMA_HISTORY_SERVER
// ============================================================
//  Archive export (history_server)
// ============================================================

bool SmaInverterDevice::open_export_session_(SmaBluetoothHub *hub, int sock) {
  if (connect_and_logon_(hub)) return true;
  char msg[96];
  int len = snprintf(msg, sizeof(msg), "# [%s] connect/logon failed\r\n", mac_string_.c_str());
  SmaBluetoothHub::send_all(sock, msg, len);
  return false;
}

void SmaInverterDevice::close_export_session_(SmaBluetoothHub *hub) {
  logoff(hub);
  hub->spp_disconnect();
}

bool SmaInverterDevice::query_archive_(SmaBluetoothHub *hub, uint32_t command, time_t from, time_t to,
                                       size_t record_size, const std::function<bool(const uint8_t *)> &on_record) {
  // The first archive query after logon is sometimes answered with an error
  // or not at all: retry it once.
  for (int attempt = 0; attempt < 2; attempt++) {
    if (hub->should_stop()) return false;
    hub->bt_flush_rx();
    do {
      pkt_id_ = (pkt_id_ + 1) & 0x7FFF;
      write_packet_header(pkt_buf_, 0x01, inv_data_.btAddress);
      write_packet(pkt_buf_, 0x09, 0xE0, 0, inv_data_.SUSyID, inv_data_.Serial);
      write_32(pkt_buf_, command);
      write_32(pkt_buf_, (uint32_t) from);
      write_32(pkt_buf_, (uint32_t) to);
      write_packet_trailer(pkt_buf_);
      write_packet_length(pkt_buf_);
    } while (!is_crc_valid(pkt_buf_[pkt_buf_pos_ - 3], pkt_buf_[pkt_buf_pos_ - 2]));
    hub->bt_send_packet(pkt_buf_, pkt_buf_pos_);

    bool answered = false;
    bool error_status = false;
    uint16_t pkt_count = 0;
    int stale = 0;
    int packets = 0;
    do {
      if (++packets > 512) break;
      E_RC rc = get_packet(hub, inv_data_.btAddress, 1);
      if (rc != E_OK || pkt_buf_pos_ < 41 || !validate_checksum()) break;
      // A late answer to an earlier request can arrive first: skip it
      if ((get_u16(pkt_buf_ + 27) & 0x7FFF) != pkt_id_) {
        if (++stale > 5) break;
        pkt_count = 1;
        continue;
      }
      answered = true;
      if (get_u16(pkt_buf_ + 23) != 0) {
        error_status = true;
        break;
      }
      if (pkt_buf_pos_ <= 44) break;  // empty archive range
      pkt_count = get_u16(pkt_buf_ + 25);
      for (size_t x = 41; x + record_size <= (size_t) pkt_buf_pos_ - 3; x += record_size) {
        if (!on_record(pkt_buf_ + x)) return false;
      }
    } while (pkt_count > 0);

    if (answered && (!error_status || attempt == 1)) return true;
    ESP_LOGD(TAG, "[%s] Archive query 0x%08X %s, retrying", mac_string_.c_str(), (unsigned) command,
             answered ? "answered with an error" : "not answered");
  }
  return false;
}

// 5-minute archive (ArchiveDayData 0x70000200): one query per day.
bool SmaInverterDevice::stream_spot_history(SmaBluetoothHub *hub, int sock, time_t from, time_t to) {
  ESP_LOGI(TAG, "[%s] Exporting 5-minute archive %ld..%ld", mac_string_.c_str(), (long) from, (long) to);
  if (!open_export_session_(hub, sock)) return true;  // reported as a # line, try the next inverter

  uint64_t prev_wh = 0;
  time_t prev_time = 0;
  uint32_t rows = 0;
  bool client_ok = true;
  auto on_record = [&](const uint8_t *p) {
    ArchiveRecord rec;
    if (!parse_archive_record(p, rec)) return true;
    if (rec.time <= prev_time) return true;  // day windows overlap by 10 min
    float power_w = archive_average_power_w(prev_wh, prev_time, rec.wh, rec.time);
    prev_wh = rec.wh;
    prev_time = rec.time;

    struct tm r_tm;
    localtime_r(&rec.time, &r_tm);
    char time_str[24];
    strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", &r_tm);
    char line[128];
    int len = snprintf(line, sizeof(line), "%ld,%s,%s,%.3f,%.0f\r\n", (long) rec.time, time_str,
                       mac_string_.c_str(), (double) rec.wh / 1000.0, power_w);
    client_ok = SmaBluetoothHub::send_all(sock, line, len);
    rows++;
    return client_ok;
  };

  for (time_t day = from; day <= to && client_ok; day += 86400) {
    // Window starts 10 min early so the first record of the day gets a power value
    query_archive_(hub, 0x70000200, day - 600, day + 86100, ARCHIVE_RECORD_SIZE, on_record);
    if (!hub->wait_or_stop(hub->query_delay_ms())) break;
  }

  close_export_session_(hub);
  ESP_LOGI(TAG, "[%s] 5-minute export: %u rows%s", mac_string_.c_str(), (unsigned) rows,
           client_ok ? "" : " (client closed the connection)");
  return client_ok;
}

// Daily lifetime totals (ArchiveMonthData 0x70200200): one query per month.
bool SmaInverterDevice::stream_daily_history(SmaBluetoothHub *hub, int sock, int start_year, int end_year) {
  ESP_LOGI(TAG, "[%s] Exporting daily totals %d..%d", mac_string_.c_str(), start_year, end_year);
  if (!open_export_session_(hub, sock)) return true;  // reported as a # line, try the next inverter

  time_t now = time(nullptr);
  struct tm tm_now {};
  localtime_r(&now, &tm_now);

  uint64_t prev_wh = 0;
  long prev_day = -1;
  uint32_t rows = 0;
  bool client_ok = true;

  for (int y = start_year; y <= end_year && client_ok; y++) {
    int last_month = (y == tm_now.tm_year + 1900) ? tm_now.tm_mon : 11;
    for (int m = 0; m <= last_month && client_ok; m++) {
      struct tm start_tm {};
      start_tm.tm_year = y - 1900;
      start_tm.tm_mon = m;
      start_tm.tm_mday = 1;
      start_tm.tm_hour = 12;
      start_tm.tm_isdst = -1;
      time_t month_start = mktime(&start_tm);

      // The query window overlaps the neighbouring months; keep only this
      // month's records, once per calendar day.
      auto on_record = [&](const uint8_t *p) {
        ArchiveRecord rec;
        if (!parse_archive_record(p, rec)) return true;
        struct tm r_tm;
        localtime_r(&rec.time, &r_tm);
        if (r_tm.tm_mon != m || r_tm.tm_year + 1900 != y) return true;
        long day = (long) (rec.time / 86400);
        if (day <= prev_day) return true;
        prev_day = day;

        double day_kwh = (prev_wh > 0 && rec.wh >= prev_wh) ? (double) (rec.wh - prev_wh) / 1000.0 : 0.0;
        prev_wh = rec.wh;

        char date_str[16];
        strftime(date_str, sizeof(date_str), "%Y-%m-%d", &r_tm);
        char line[128];
        int len = snprintf(line, sizeof(line), "%ld,%s,%s,%.3f,%.3f\r\n", (long) rec.time, date_str,
                           mac_string_.c_str(), (double) rec.wh / 1000.0, day_kwh);
        client_ok = SmaBluetoothHub::send_all(sock, line, len);
        rows++;
        return client_ok;
      };

      query_archive_(hub, 0x70200200, month_start - 2 * 86400, month_start + 33 * 86400, ARCHIVE_RECORD_SIZE,
                     on_record);
      if (!hub->wait_or_stop(hub->query_delay_ms())) break;
    }
    if (hub->should_stop()) break;
  }

  close_export_session_(hub);
  ESP_LOGI(TAG, "[%s] Daily export: %u rows%s", mac_string_.c_str(), (unsigned) rows,
           client_ok ? "" : " (client closed the connection)");
  return client_ok;
}

// User event log (ArchiveEventData 0x70100200): 30-day chunks keep each
// answer to a few packets.
bool SmaInverterDevice::stream_event_log(SmaBluetoothHub *hub, int sock, time_t from, time_t to) {
  ESP_LOGI(TAG, "[%s] Exporting event log %ld..%ld", mac_string_.c_str(), (long) from, (long) to);
  if (!open_export_session_(hub, sock)) return true;  // reported as a # line, try the next inverter

  uint32_t rows = 0;
  bool client_ok = true;
  auto on_record = [&](const uint8_t *p) {
    SmaEventData ev;
    memcpy(&ev, p, sizeof(ev));
    if (ev.date_time == 0) return true;

    time_t ev_time = (time_t) ev.date_time;
    struct tm e_tm;
    localtime_r(&ev_time, &e_tm);
    char time_str[24];
    strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", &e_tm);
    uint8_t category = event_category(ev.event_flags);
    std::string desc = lookup_event_code(ev.event_code, category);

    char line[256];
    int len = snprintf(line, sizeof(line), "%ld,%s,%s,%u,%u,0x%04X,%u,%u,%lu,%lu,\"%s\"\r\n", (long) ev_time,
                       time_str, mac_string_.c_str(), (unsigned) ev.entry_id, (unsigned) ev.event_code,
                       (unsigned) ev.event_flags, (unsigned) category, (unsigned) event_type(ev.event_flags),
                       (unsigned long) ev.group, (unsigned long) ev.tag, desc.c_str());
    if (len >= (int) sizeof(line)) len = sizeof(line) - 1;
    client_ok = SmaBluetoothHub::send_all(sock, line, len);
    rows++;
    return client_ok;
  };

  const time_t chunk = (time_t) 30 * 86400;
  for (time_t cur = from; cur <= to && client_ok; cur += chunk) {
    time_t chunk_end = std::min(cur + chunk - 1, to);
    query_archive_(hub, 0x70100200, cur, chunk_end, sizeof(SmaEventData), on_record);
    if (!hub->wait_or_stop(hub->query_delay_ms())) break;
  }

  close_export_session_(hub);
  ESP_LOGI(TAG, "[%s] Event export: %u rows%s", mac_string_.c_str(), (unsigned) rows,
           client_ok ? "" : " (client closed the connection)");
  return client_ok;
}
#endif  // USE_SMA_HISTORY_SERVER

}  // namespace sma_bluetooth
}  // namespace esphome
