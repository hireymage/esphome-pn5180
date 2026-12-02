#include "pn5180.h"

#include <algorithm>
#include <cctype>
#include <cinttypes>
#include <cstring>

#include "esphome/core/log.h"

namespace esphome::pn5180 {

ESPHOME_LOG_TAG(TAG, "pn5180");

PN5180Component *PN5180Component::rf_owner_ = nullptr;  // NOLINT

// ---- host interface commands (datasheet 11.4.3.3) ----
static constexpr uint8_t CMD_WRITE_REGISTER = 0x00;
static constexpr uint8_t CMD_WRITE_REGISTER_OR_MASK = 0x01;
static constexpr uint8_t CMD_WRITE_REGISTER_AND_MASK = 0x02;
static constexpr uint8_t CMD_READ_REGISTER = 0x04;
static constexpr uint8_t CMD_READ_EEPROM = 0x07;
static constexpr uint8_t CMD_SEND_DATA = 0x09;
static constexpr uint8_t CMD_READ_DATA = 0x0A;
static constexpr uint8_t CMD_LOAD_RF_CONFIG = 0x11;
static constexpr uint8_t CMD_RF_ON = 0x16;
static constexpr uint8_t CMD_RF_OFF = 0x17;

// ---- registers ----
static constexpr uint8_t REG_SYSTEM_CONFIG = 0x00;
static constexpr uint8_t REG_IRQ_STATUS = 0x02;
static constexpr uint8_t REG_CRC_RX_CONFIG = 0x12;
static constexpr uint8_t REG_RX_STATUS = 0x13;
static constexpr uint8_t REG_CRC_TX_CONFIG = 0x19;
static constexpr uint8_t REG_RF_STATUS = 0x1D;

// ---- EEPROM ----
static constexpr uint8_t EEPROM_PRODUCT_VERSION = 0x10;  // product (2), firmware (2), EEPROM (2) version
static constexpr uint8_t EEPROM_IDLE_IRQ_AFTER_BOOT = 0x16;

// ---- bits ----
static constexpr uint32_t IRQ_RX = 1u << 0;
static constexpr uint32_t IRQ_IDLE = 1u << 2;
static constexpr uint32_t IRQ_RF_ACTIVE_ERROR = 1u << 10;
static constexpr uint32_t IRQ_GENERAL_ERROR = 1u << 17;
static constexpr uint32_t SYSTEM_CONFIG_CLEAR_COMMAND = 0xFFFFFFF8;  // transceiver command bits [2:0] -> IDLE
static constexpr uint32_t SYSTEM_CONFIG_TRANSCEIVE = 0x00000003;
static constexpr uint32_t SYSTEM_CONFIG_CLEAR_CRYPTO = 0xFFFFFFBF;  // MFC_CRYPTO_ON off
static constexpr uint32_t RF_STATUS_TX_RF_ON = 1u << 17;
static constexpr uint32_t RX_STATUS_BYTES_MASK = 0x1FF;
static constexpr uint32_t RX_STATUS_DATA_INTEGRITY_ERROR = 1u << 16;
static constexpr uint32_t RX_STATUS_PROTOCOL_ERROR = 1u << 17;
static constexpr uint32_t RX_STATUS_COLLISION = 1u << 18;
static constexpr uint8_t RX_STATUS_COLL_POS_SHIFT = 19;
static constexpr uint32_t RX_STATUS_COLL_POS_MASK = 0x7F;
static constexpr uint32_t CRC_RX_BIT_ALIGN_MASK = 0x1C0;  // bits [8:6]
static constexpr uint8_t CRC_RX_BIT_ALIGN_SHIFT = 6;
static constexpr uint32_t CRC_RX_VALUES_AFTER_COLLISION = 0x200;
static constexpr uint8_t TS_WAIT_TRANSMIT = 1;

// ---- RF configurations (LOAD_RF_CONFIG, TX value; RX = TX | 0x80) ----
static constexpr uint8_t RF_CONFIG_ISO14443A_106 = 0x00;
static constexpr uint8_t RF_CONFIG_ISO15693_ASK100 = 0x0D;

// ---- timing ----
static constexpr uint32_t BUSY_TIMEOUT_US = 2000;      // ordinary register / data command
static constexpr uint32_t BUSY_HIGH_TIMEOUT_US = 1000; // BUSY goes high right after the last SPI bit
// The card answers WUPA after ~90 us (FDT) with a 2 byte ATQA; 1 ms leaves a wide margin and is what a scan
// without a card costs. Anticollision / SELECT frames are longer (up to 9 bytes out, 5 back).
static constexpr uint32_t ISO14443A_WUPA_TIMEOUT_US = 1000;
static constexpr uint32_t ISO14443A_FRAME_TIMEOUT_US = 3000;
static constexpr uint32_t ISO15693_ANSWER_TIMEOUT_MS = 12;  // transmit ~1.5 ms + answer ~4.5 ms, twice that
static constexpr uint32_t GUARD_TIME_MS = 7;    // field on before the first command (>= 5.1 ms)
static constexpr uint32_t LOAD_CONFIG_TIMEOUT_MS = 50;
static constexpr uint32_t RF_ON_TIMEOUT_MS = 50;
static constexpr uint32_t RF_OFF_TIMEOUT_MS = 50;
static constexpr uint32_t RESET_HOLD_MS = 2;
static constexpr uint32_t BOOT_MIN_MS = 10;
static constexpr uint32_t BOOT_TIMEOUT_MS = 500;
static constexpr uint32_t BACKOFF_MAX_MS = 30000;
static constexpr uint8_t ISO15693_MAX_FRAMES = 24;
static constexpr uint8_t ISO14443A_MAX_COLLISIONS = 32;

static const char *state_to_string(uint8_t state) {
  static const char *const NAMES[] = {"RESET_HOLD", "RESET_BOOT", "BACKOFF",    "IDLE",        "LOAD_CONFIG",
                                      "RF_ON",      "GUARD/POLL", "ISO15693_RX", "RF_OFF"};
  return state < sizeof(NAMES) / sizeof(NAMES[0]) ? NAMES[state] : "?";
}

const char *protocol_to_string(Protocol protocol) {
  switch (protocol) {
    case Protocol::ISO14443A:
      return "ISO14443A";
    case Protocol::ISO15693:
      return "ISO15693";
    default:
      return "";
  }
}

static std::string uid_hex_only(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (char ch : s) {
    if (std::isxdigit(static_cast<unsigned char>(ch)))
      out += static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  }
  return out;
}

bool uid_equals(const std::string &a, const std::string &b) {
  const std::string ha = uid_hex_only(a);
  return !ha.empty() && ha == uid_hex_only(b);
}

// A 4 byte UID starting with 0x08 is a random ID (ISO14443-3): phones and some smart cards make up a new one every
// time the field comes on. For presence all random IDs count as the same card, otherwise every scan would publish.
static bool is_random_uid(const std::vector<uint8_t> &uid) { return uid.size() == 4 && uid[0] == 0x08; }

static bool same_card(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b) {
  if (a == b)
    return true;
  return is_random_uid(a) && is_random_uid(b);
}

#ifdef USE_BINARY_SENSOR
void PN5180BinarySensor::process(const std::vector<uint8_t> &uid) {
  bool on = this->uid_.empty() ? !uid.empty() : (uid == this->uid_);
  if (!this->has_state() || this->state != on)
    this->publish_state(on);
}
#endif

// =====================================================================================================
// Component
// =====================================================================================================

void PN5180Component::setup() {
  this->spi_setup();
  this->busy_pin_->setup();
  this->reset_pin_->setup();
  this->order_count_ = 0;

#ifdef USE_TEXT_SENSOR
  if (this->uid_text_sensor_ != nullptr)
    this->uid_text_sensor_->publish_state("");
  if (this->protocol_text_sensor_ != nullptr)
    this->protocol_text_sensor_->publish_state("");
#endif
#ifdef USE_BINARY_SENSOR
  for (auto *bs : this->binary_sensors_)
    bs->process({});
#endif
  // The reset is a state machine as well: setup() does not wait for the boot.
  this->start_reset_();
}

void PN5180Component::dump_config() {
  ESP_LOGCONFIG(TAG, "PN5180 '%s':", this->name_);
  LOG_PIN("  CS Pin: ", this->cs_);
  LOG_PIN("  BUSY Pin: ", this->busy_pin_);
  LOG_PIN("  RST Pin: ", this->reset_pin_);
  ESP_LOGCONFIG(TAG,
                "  Scan interval: %" PRIu32 " ms\n"
                "  Clear UID after: %" PRIu32 " ms\n"
                "  Protocols: ISO14443A %s, ISO15693 %s",
                this->scan_interval_, this->clear_after_, this->iso14443a_enabled_ ? "on" : "off",
                this->iso15693_enabled_ ? "on" : "off");
  if (this->online_) {
    ESP_LOGCONFIG(TAG, "  Product version: %u.%u, firmware: %u.%u, EEPROM: %u.%u", this->product_version_ >> 8,
                  this->product_version_ & 0xFF, this->firmware_version_ >> 8, this->firmware_version_ & 0xFF,
                  this->eeprom_version_ >> 8, this->eeprom_version_ & 0xFF);
  } else {
    ESP_LOGW(TAG, "  The reader does not respond (yet); resets so far: %" PRIu32, this->reset_count_);
  }
#ifdef USE_TEXT_SENSOR
  LOG_TEXT_SENSOR("  ", "UID", this->uid_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Protocol", this->protocol_text_sensor_);
#endif
}

void PN5180Component::request_reset() { this->reset_requested_ = true; }

void PN5180Component::set_state_(State state, uint32_t wait_ms) {
  this->state_ = state;
  this->state_since_ = millis();
  this->state_wait_ms_ = wait_ms;
}

bool PN5180Component::release_token_() {
  bool owned = rf_owner_ == this;
  if (owned)
    rf_owner_ = nullptr;
  this->high_freq_.stop();
  return owned;
}

void PN5180Component::loop() {
  const uint32_t t0 = micros();
  const State before = this->state_;
  this->step_();
  const uint32_t took = micros() - t0;
  if (took > this->stat_loop_us_max_) {
    this->stat_loop_us_max_ = took;
    this->stat_loop_max_state_ = static_cast<uint8_t>(before);
  }
  if (millis() - this->stats_since_ >= 30000)
    this->log_stats_();
}

void PN5180Component::log_stats_() {
  ESP_LOGD(TAG,
           "[%s] %s, %" PRIu32 " scans in %" PRIu32 " s, scan avg %" PRIu32 " ms / max %" PRIu32
           " ms, longest loop() %" PRIu32 " us (%s), errors %" PRIu32,
           this->name_, this->online_ ? "online" : "OFFLINE", this->stat_cycles_,
           (millis() - this->stats_since_) / 1000,
           this->stat_cycles_ ? this->stat_cycle_us_sum_ / this->stat_cycles_ / 1000 : 0,
           this->stat_cycle_us_max_ / 1000, this->stat_loop_us_max_, state_to_string(this->stat_loop_max_state_), this->stat_errors_);
  this->stats_since_ = millis();
  this->stat_cycles_ = 0;
  this->stat_cycle_us_sum_ = 0;
  this->stat_cycle_us_max_ = 0;
  this->stat_loop_us_max_ = 0;
  this->stat_errors_ = 0;
}

void PN5180Component::step_() {
  const uint32_t now = millis();
  const uint32_t elapsed = now - this->state_since_;

  if (this->reset_requested_) {
    this->reset_requested_ = false;
    ESP_LOGI(TAG, "[%s] Reset requested", this->name_);
    this->release_token_();
    this->start_reset_();
    return;
  }

  switch (this->state_) {
    case State::RESET_HOLD:
      if (elapsed >= this->state_wait_ms_) {
        this->reset_pin_->digital_write(true);
        this->set_state_(State::RESET_BOOT, BOOT_TIMEOUT_MS);
      }
      break;

    case State::RESET_BOOT: {
      if (elapsed < BOOT_MIN_MS)
        break;
      bool booted = false;
      uint32_t irq = 0;
      if (!this->busy_pin_->digital_read() && this->read_register_(REG_IRQ_STATUS, &irq) && irq != 0xFFFFFFFF &&
          (irq & IRQ_IDLE) != 0) {
        booted = true;
      } else if (elapsed >= this->state_wait_ms_) {
        // The IDLE IRQ after boot can be switched off in the EEPROM; an answering EEPROM that says so counts too.
        uint8_t idle_after_boot = 0xFF;
        booted = this->read_eeprom_(EEPROM_IDLE_IRQ_AFTER_BOOT, &idle_after_boot, 1) && idle_after_boot == 0x00;
        if (!booted) {
          this->fail_("boot");
          break;
        }
      }
      if (booted && !this->finish_boot_())
        this->fail_("identification");
      break;
    }

    case State::BACKOFF:
      if (elapsed >= this->state_wait_ms_)
        this->start_reset_();
      break;

    case State::IDLE:
      if (rf_owner_ == nullptr && (this->first_cycle_ || now - this->last_cycle_start_ >= this->scan_interval_))
        this->start_cycle_();
      break;

    case State::WAIT_LOAD_CONFIG:
      if (!this->busy_pin_->digital_read()) {
        // Field on with RF collision avoidance: the PN5180 refuses when another field is present.
        const uint8_t cmd[2] = {CMD_RF_ON, 0x00};
        if (!this->clear_irqs_() || !this->send_async_(cmd, sizeof(cmd), RF_ON_TIMEOUT_MS)) {
          this->fail_("RF_ON");
        } else {
          this->set_state_(State::WAIT_RF_ON, RF_ON_TIMEOUT_MS);
        }
      } else if (elapsed > this->state_wait_ms_) {
        this->fail_("LOAD_RF_CONFIG (BUSY stuck)");
      }
      break;

    case State::WAIT_RF_ON:
      if (!this->busy_pin_->digital_read()) {
        uint32_t rf_status = 0;
        if (!this->read_register_(REG_RF_STATUS, &rf_status)) {
          this->fail_("RF_STATUS");
          break;
        }
        if (rf_status & RF_STATUS_TX_RF_ON) {
          this->set_state_(State::GUARD, GUARD_TIME_MS);
          break;
        }
        uint32_t irq = 0;
        this->read_register_(REG_IRQ_STATUS, &irq);
        if (irq & IRQ_RF_ACTIVE_ERROR) {
          ESP_LOGD(TAG, "[%s] Field not switched on: an external RF field is present", this->name_);
          this->protocol_done_(Protocol::NONE, {});
        } else {
          ESP_LOGW(TAG, "[%s] RF field did not come on (RF_STATUS 0x%08" PRIX32 ", IRQ 0x%08" PRIX32 ")", this->name_,
                   rf_status, irq);
          this->fail_("RF_ON");
        }
      } else if (elapsed > this->state_wait_ms_) {
        this->fail_("RF_ON (BUSY stuck)");
      }
      break;

    case State::GUARD: {
      if (elapsed < this->state_wait_ms_)
        break;
      const Protocol protocol = this->order_[this->order_index_];
      if (protocol == Protocol::ISO14443A) {
        std::vector<uint8_t> uid;
        RfResult res = this->poll_14443a_(uid);
        if (res == RfResult::FATAL) {
          this->fail_("ISO14443A poll");
        } else {
          if (res == RfResult::COLLISION || res == RfResult::RX_ERROR) {
            ESP_LOGV(TAG, "[%s] ISO14443A card present but not readable this time", this->name_);
          }
          this->protocol_done_(res == RfResult::OK ? Protocol::ISO14443A : Protocol::NONE, uid);
        }
      } else {
        this->inv_mask_len_ = 0;
        this->inv_mask_val_ = 0;
        this->inv_frames_ = 0;
        this->inv_retries_ = 0;
        if (!this->set_rx_align_(0) || !this->write_register_or_(REG_CRC_RX_CONFIG, 0x01) ||
            !this->write_register_or_(REG_CRC_TX_CONFIG, 0x01) || !this->send_15693_inventory_()) {
          this->fail_("ISO15693 inventory");
        } else {
          this->set_state_(State::WAIT_15693_ANSWER);
        }
      }
      break;
    }

    case State::WAIT_15693_ANSWER:
      this->handle_15693_answer_();
      break;

    case State::WAIT_RF_OFF:
      if (!this->busy_pin_->digital_read()) {
        uint32_t rf_status = 0;
        if (!this->read_register_(REG_RF_STATUS, &rf_status)) {
          this->fail_("RF_STATUS");
          break;
        }
        if (rf_status & RF_STATUS_TX_RF_ON) {
          if (elapsed > this->state_wait_ms_)
            this->fail_("RF_OFF (field stays on)");
          break;
        }
        if (this->cycle_protocol_ != Protocol::NONE || this->order_index_ + 1 >= this->order_count_) {
          this->end_cycle_();
        } else {
          this->order_index_++;
          this->start_protocol_();
        }
      } else if (elapsed > this->state_wait_ms_) {
        this->fail_("RF_OFF (BUSY stuck)");
      }
      break;
  }

  // A reader that is offline cannot report the card gone: clear the UID on time anyway.
  if (!this->online_ && !this->current_uid_.empty() && now - this->last_seen_ >= this->clear_after_)
    this->publish_card_({}, Protocol::NONE);
}

// -----------------------------------------------------------------------------------------------------
// reset / boot
// -----------------------------------------------------------------------------------------------------

void PN5180Component::start_reset_() {
  // RST low switches the field off at once.
  this->reset_pin_->digital_write(false);
  this->online_ = false;
  this->reset_count_++;
  this->set_state_(State::RESET_HOLD, RESET_HOLD_MS);
}

bool PN5180Component::finish_boot_() {
  uint8_t versions[6];
  if (!this->read_eeprom_(EEPROM_PRODUCT_VERSION, versions, sizeof(versions)))
    return false;
  this->product_version_ = (uint16_t(versions[1]) << 8) | versions[0];
  this->firmware_version_ = (uint16_t(versions[3]) << 8) | versions[2];
  this->eeprom_version_ = (uint16_t(versions[5]) << 8) | versions[4];
  // A missing or dead reader reads as all ones or all zeros.
  const uint8_t major = this->firmware_version_ >> 8;
  if (this->firmware_version_ == 0xFFFF || this->firmware_version_ == 0x0000 || major < 2 || major > 9) {
    ESP_LOGW(TAG, "[%s] Implausible firmware version 0x%04X", this->name_, this->firmware_version_);
    return false;
  }
  if (!this->set_idle_())
    return false;
  const uint8_t rf_off[2] = {CMD_RF_OFF, 0x00};
  if (!this->transceive_(rf_off, sizeof(rf_off), nullptr, 0))
    return false;

  if (this->reset_attempts_ > 0 || this->reset_count_ > 1) {
    ESP_LOGI(TAG, "[%s] Reader is back online (firmware %u.%u)", this->name_, major, this->firmware_version_ & 0xFF);
  } else {
    ESP_LOGI(TAG, "[%s] Reader ready, product %u.%u, firmware %u.%u, EEPROM %u.%u", this->name_,
             this->product_version_ >> 8, this->product_version_ & 0xFF, major, this->firmware_version_ & 0xFF,
             this->eeprom_version_ >> 8, this->eeprom_version_ & 0xFF);
  }
  this->reset_attempts_ = 0;
  this->online_ = true;
  this->status_clear_warning();
  this->set_state_(State::IDLE);
  return true;
}

void PN5180Component::fail_(const char *what) {
  this->error_count_++;
  this->stat_errors_++;
  // Field off at once, whatever state the chip is in.
  this->reset_pin_->digital_write(false);
  this->release_token_();
  const bool was_online = this->online_;
  this->online_ = false;
  this->process_scan_result_(true);

  if (this->reset_attempts_ < 255)
    this->reset_attempts_++;
  if (this->reset_attempts_ == 1) {
    if (was_online) {
      ESP_LOGW(TAG, "[%s] %s failed, resetting the reader", this->name_, what);
      // a single glitch: reset right away
      this->start_reset_();
      return;
    }
    ESP_LOGW(TAG, "[%s] %s failed: check wiring and supply (3.3 V and 5 V)", this->name_, what);
  } else {
    ESP_LOGD(TAG, "[%s] %s failed (attempt %u)", this->name_, what, this->reset_attempts_);
  }
  this->status_set_warning(LOG_STR("PN5180 not responding"));
  uint32_t backoff = 500u << std::min<uint8_t>(this->reset_attempts_ - 1, 6);
  if (backoff > BACKOFF_MAX_MS)
    backoff = BACKOFF_MAX_MS;
  // RST stays low during the pause: the chip stays quiet and its field off.
  this->set_state_(State::BACKOFF, backoff);
}

// -----------------------------------------------------------------------------------------------------
// scan cycle
// -----------------------------------------------------------------------------------------------------

void PN5180Component::start_cycle_() {
  rf_owner_ = this;
  this->high_freq_.start();
  this->first_cycle_ = false;
  this->last_cycle_start_ = millis();
  this->cycle_start_us_ = micros();
  this->cycle_protocol_ = Protocol::NONE;
  this->cycle_uid_.clear();

  // The protocol of the card found last goes first: a card left on the reader is found with one field.
  this->order_count_ = 0;
  const bool iso15693_first = this->last_found_protocol_ == Protocol::ISO15693;
  if (iso15693_first && this->iso15693_enabled_)
    this->order_[this->order_count_++] = Protocol::ISO15693;
  if (this->iso14443a_enabled_)
    this->order_[this->order_count_++] = Protocol::ISO14443A;
  if (!iso15693_first && this->iso15693_enabled_)
    this->order_[this->order_count_++] = Protocol::ISO15693;
  this->order_index_ = 0;
  this->start_protocol_();
}

void PN5180Component::start_protocol_() {
  const Protocol protocol = this->order_[this->order_index_];
  const uint8_t tx = protocol == Protocol::ISO14443A ? RF_CONFIG_ISO14443A_106 : RF_CONFIG_ISO15693_ASK100;
  const uint8_t cmd[3] = {CMD_LOAD_RF_CONFIG, tx, static_cast<uint8_t>(tx | 0x80)};
  if (!this->set_idle_() || !this->send_async_(cmd, sizeof(cmd), LOAD_CONFIG_TIMEOUT_MS)) {
    this->fail_("LOAD_RF_CONFIG");
    return;
  }
  this->set_state_(State::WAIT_LOAD_CONFIG, LOAD_CONFIG_TIMEOUT_MS);
}

void PN5180Component::protocol_done_(Protocol found, const std::vector<uint8_t> &uid) {
  if (found != Protocol::NONE && !uid.empty()) {
    this->cycle_protocol_ = found;
    this->cycle_uid_ = uid;
  }
  // The field goes off after every protocol: cards reset, and the next reader may switch its field on.
  const uint8_t cmd[2] = {CMD_RF_OFF, 0x00};
  if (!this->set_idle_() || !this->send_async_(cmd, sizeof(cmd), RF_OFF_TIMEOUT_MS)) {
    this->fail_("RF_OFF");
    return;
  }
  this->set_state_(State::WAIT_RF_OFF, RF_OFF_TIMEOUT_MS);
}

void PN5180Component::end_cycle_() {
  const uint32_t took = micros() - this->cycle_start_us_;
  this->stat_cycles_++;
  this->stat_cycle_us_sum_ += took;
  if (took > this->stat_cycle_us_max_)
    this->stat_cycle_us_max_ = took;
  this->release_token_();
  this->reset_attempts_ = 0;
  this->process_scan_result_(false);
  this->set_state_(State::IDLE);
}

void PN5180Component::process_scan_result_(bool error) {
  const uint32_t now = millis();
  if (!error && this->cycle_protocol_ != Protocol::NONE) {
    this->last_seen_ = now;
    this->last_found_protocol_ = this->cycle_protocol_;
    if (!same_card(this->cycle_uid_, this->current_uid_))
      this->publish_card_(this->cycle_uid_, this->cycle_protocol_);
    return;
  }
  // Not found (or the reader failed): the UID stays until the card has been missing for clear_after.
  if (!this->current_uid_.empty() && now - this->last_seen_ >= this->clear_after_)
    this->publish_card_({}, Protocol::NONE);
}

std::string PN5180Component::format_uid(const std::vector<uint8_t> &uid) const {
  static const char *const HEX_CHARS = "0123456789ABCDEF";
  std::string out;
  out.reserve(uid.size() * (2 + this->uid_separator_.size()));
  for (size_t i = 0; i < uid.size(); i++) {
    if (i > 0)
      out += this->uid_separator_;
    out += HEX_CHARS[uid[i] >> 4];
    out += HEX_CHARS[uid[i] & 0x0F];
  }
  return out;
}

void PN5180Component::publish_card_(const std::vector<uint8_t> &uid, Protocol protocol) {
  if (!this->current_uid_.empty()) {
    const std::string old = this->format_uid(this->current_uid_);
    ESP_LOGD(TAG, "[%s] Card removed: %s", this->name_, old.c_str());
    for (auto *trigger : this->triggers_ontagremoved_)
      trigger->trigger(old);
  }
  this->current_uid_ = uid;
  this->current_protocol_ = protocol;
  const std::string text = this->format_uid(uid);
  if (!uid.empty()) {
    ESP_LOGI(TAG, "[%s] Card %s (%s%s)", this->name_, text.c_str(), protocol_to_string(protocol),
             is_random_uid(uid) ? ", random UID" : "");
  }
#ifdef USE_TEXT_SENSOR
  if (this->uid_text_sensor_ != nullptr)
    this->uid_text_sensor_->publish_state(text);
  if (this->protocol_text_sensor_ != nullptr)
    this->protocol_text_sensor_->publish_state(protocol_to_string(protocol));
#endif
#ifdef USE_BINARY_SENSOR
  for (auto *bs : this->binary_sensors_)
    bs->process(uid);
#endif
  if (!uid.empty()) {
    for (auto *trigger : this->triggers_ontag_)
      trigger->trigger(text);
  }
}

// -----------------------------------------------------------------------------------------------------
// SPI host interface
// -----------------------------------------------------------------------------------------------------

bool PN5180Component::wait_busy_(bool level, uint32_t timeout_us) {
  const uint32_t start = micros();
  while (this->busy_pin_->digital_read() != level) {
    if (micros() - start > timeout_us)
      return false;
  }
  return true;
}

// One SPI frame framed by NSS. The PN5180 raises BUSY right after the last bit, while NSS is still low; NSS may go
// high only then. A reader that is missing never raises BUSY, which is how it is noticed.
bool PN5180Component::frame_(uint8_t *data, size_t len) {
  this->enable();
  this->transfer_array(data, len);
  const bool ok = this->wait_busy_(true, BUSY_HIGH_TIMEOUT_US);
  this->disable();
  return ok;
}

bool PN5180Component::transceive_(const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len) {
  uint8_t buf[32];
  if (tx_len > sizeof(buf) || rx_len > sizeof(buf))
    return false;
  if (!this->wait_busy_(false, BUSY_TIMEOUT_US))
    return false;
  std::memcpy(buf, tx, tx_len);
  if (!this->frame_(buf, tx_len) || !this->wait_busy_(false, BUSY_TIMEOUT_US))
    return false;
  if (rx_len == 0)
    return true;
  std::memset(buf, 0xFF, rx_len);
  if (!this->frame_(buf, rx_len) || !this->wait_busy_(false, BUSY_TIMEOUT_US))
    return false;
  std::memcpy(rx, buf, rx_len);
  return true;
}

// Sends a command whose execution takes long (LOAD_RF_CONFIG, RF_ON, RF_OFF): loop() waits for BUSY low.
bool PN5180Component::send_async_(const uint8_t *tx, size_t tx_len, uint32_t timeout_ms) {
  uint8_t buf[8];
  if (tx_len > sizeof(buf) || !this->wait_busy_(false, BUSY_TIMEOUT_US))
    return false;
  std::memcpy(buf, tx, tx_len);
  this->busy_deadline_ms_ = millis() + timeout_ms;
  return this->frame_(buf, tx_len);
}

static void put_u32(uint8_t *p, uint32_t v) {
  p[0] = v & 0xFF;
  p[1] = (v >> 8) & 0xFF;
  p[2] = (v >> 16) & 0xFF;
  p[3] = (v >> 24) & 0xFF;
}

bool PN5180Component::write_register_(uint8_t reg, uint32_t value) {
  uint8_t cmd[6] = {CMD_WRITE_REGISTER, reg};
  put_u32(cmd + 2, value);
  return this->transceive_(cmd, sizeof(cmd), nullptr, 0);
}

bool PN5180Component::write_register_or_(uint8_t reg, uint32_t mask) {
  uint8_t cmd[6] = {CMD_WRITE_REGISTER_OR_MASK, reg};
  put_u32(cmd + 2, mask);
  return this->transceive_(cmd, sizeof(cmd), nullptr, 0);
}

bool PN5180Component::write_register_and_(uint8_t reg, uint32_t mask) {
  uint8_t cmd[6] = {CMD_WRITE_REGISTER_AND_MASK, reg};
  put_u32(cmd + 2, mask);
  return this->transceive_(cmd, sizeof(cmd), nullptr, 0);
}

bool PN5180Component::read_register_(uint8_t reg, uint32_t *value) {
  const uint8_t cmd[2] = {CMD_READ_REGISTER, reg};
  uint8_t rx[4];
  if (!this->transceive_(cmd, sizeof(cmd), rx, sizeof(rx)))
    return false;
  *value = (uint32_t(rx[3]) << 24) | (uint32_t(rx[2]) << 16) | (uint32_t(rx[1]) << 8) | rx[0];
  return true;
}

bool PN5180Component::read_eeprom_(uint8_t addr, uint8_t *buffer, uint8_t len) {
  const uint8_t cmd[3] = {CMD_READ_EEPROM, addr, len};
  return this->transceive_(cmd, sizeof(cmd), buffer, len);
}

bool PN5180Component::set_idle_() {
  return this->write_register_and_(REG_SYSTEM_CONFIG, SYSTEM_CONFIG_CLEAR_COMMAND) && this->clear_irqs_();
}

// -----------------------------------------------------------------------------------------------------
// RF exchange
// -----------------------------------------------------------------------------------------------------

bool PN5180Component::start_transmit_(const uint8_t *tx, size_t tx_len, uint8_t valid_bits) {
  if (tx_len == 0 || tx_len > 16)
    return false;
  if (!this->set_idle_() || !this->write_register_or_(REG_SYSTEM_CONFIG, SYSTEM_CONFIG_TRANSCEIVE))
    return false;
  // The transceiver needs a moment to reach WAIT_TRANSMIT.
  const uint32_t start = micros();
  while (true) {
    uint32_t rf_status = 0;
    if (!this->read_register_(REG_RF_STATUS, &rf_status))
      return false;
    if (((rf_status >> 24) & 0x07) == TS_WAIT_TRANSMIT)
      break;
    if (micros() - start > BUSY_TIMEOUT_US) {
      ESP_LOGW(TAG, "[%s] Transceiver did not reach WAIT_TRANSMIT (RF_STATUS 0x%08" PRIX32 ")", this->name_,
               rf_status);
      return false;
    }
  }
  if (!this->clear_irqs_())
    return false;
  uint8_t cmd[18];
  cmd[0] = CMD_SEND_DATA;
  cmd[1] = valid_bits;
  std::memcpy(cmd + 2, tx, tx_len);
  return this->transceive_(cmd, tx_len + 2, nullptr, 0);
}

RfResult PN5180Component::finish_receive_(uint32_t irq, uint8_t *rx, size_t rx_size, size_t *rx_len,
                                          uint32_t *rx_status) {
  *rx_len = 0;
  if (rx_status != nullptr)
    *rx_status = 0;
  if ((irq & IRQ_RX) == 0)
    return (irq & IRQ_GENERAL_ERROR) ? RfResult::RX_ERROR : RfResult::TIMEOUT;

  uint32_t status = 0;
  if (!this->read_register_(REG_RX_STATUS, &status))
    return RfResult::FATAL;
  if (rx_status != nullptr)
    *rx_status = status;
  size_t len = status & RX_STATUS_BYTES_MASK;
  RfResult result;
  if (status & RX_STATUS_COLLISION) {
    result = RfResult::COLLISION;
  } else if (irq & IRQ_GENERAL_ERROR) {
    result = RfResult::RX_ERROR;
    len = 0;  // the reception buffer is not trustworthy after a general error
  } else if (status & (RX_STATUS_PROTOCOL_ERROR | RX_STATUS_DATA_INTEGRITY_ERROR)) {
    result = RfResult::RX_ERROR;
  } else {
    result = RfResult::OK;
  }
  if (len > rx_size) {
    if (result == RfResult::OK)
      result = RfResult::RX_ERROR;
    len = rx_size;
  }
  if (len > 0) {
    const uint8_t cmd[2] = {CMD_READ_DATA, 0x00};
    if (!this->transceive_(cmd, sizeof(cmd), rx, len))
      return RfResult::FATAL;
    *rx_len = len;
  }
  return result;
}

RfResult PN5180Component::rf_exchange_(const uint8_t *tx, size_t tx_len, uint8_t valid_bits, uint8_t *rx,
                                       size_t rx_size, size_t *rx_len, uint32_t *rx_status, uint32_t timeout_us) {
  *rx_len = 0;
  if (!this->start_transmit_(tx, tx_len, valid_bits))
    return RfResult::FATAL;
  const uint32_t start = micros();
  uint32_t irq = 0;
  while (true) {
    if (!this->read_register_(REG_IRQ_STATUS, &irq))
      return RfResult::FATAL;
    if (irq & (IRQ_RX | IRQ_GENERAL_ERROR))
      break;
    if (micros() - start > timeout_us) {
      irq = 0;
      break;
    }
  }
  RfResult result = this->finish_receive_(irq, rx, rx_size, rx_len, rx_status);
  if (result == RfResult::FATAL)
    return result;
  // Stops a receiver still waiting after a timeout and clears the IRQs for the next frame.
  if (!this->set_idle_())
    return RfResult::FATAL;
  return result;
}

// -----------------------------------------------------------------------------------------------------
// ISO14443A: WUPA, anticollision and SELECT over all cascade levels (4, 7 or 10 byte UID)
// -----------------------------------------------------------------------------------------------------

bool PN5180Component::set_rx_align_(uint8_t align) {
  if (!this->write_register_and_(REG_CRC_RX_CONFIG, ~(CRC_RX_BIT_ALIGN_MASK | CRC_RX_VALUES_AFTER_COLLISION)))
    return false;
  if (align == 0)
    return true;
  return this->write_register_or_(REG_CRC_RX_CONFIG,
                                  (uint32_t(align) << CRC_RX_BIT_ALIGN_SHIFT) | CRC_RX_VALUES_AFTER_COLLISION);
}

RfResult PN5180Component::poll_14443a_(std::vector<uint8_t> &uid) {
  uid.clear();
  // No MIFARE crypto, no CRC for WUPA and the anticollision frames.
  if (!this->write_register_and_(REG_SYSTEM_CONFIG, SYSTEM_CONFIG_CLEAR_CRYPTO) ||
      !this->write_register_and_(REG_CRC_RX_CONFIG, 0xFFFFFFFE) ||
      !this->write_register_and_(REG_CRC_TX_CONFIG, 0xFFFFFFFE) || !this->set_rx_align_(0))
    return RfResult::FATAL;

  // WUPA (7 bit short frame) also wakes cards in HALT state.
  const uint8_t wupa = 0x52;
  uint8_t atqa[2] = {0, 0};
  size_t n = 0;
  RfResult res = this->rf_exchange_(&wupa, 1, 7, atqa, sizeof(atqa), &n, nullptr, ISO14443A_WUPA_TIMEOUT_US);
  if (res == RfResult::FATAL || res == RfResult::TIMEOUT)
    return res;
  // OK, collision (several cards) or a damaged ATQA: cards are present.
  if (n == 0)
    return RfResult::RX_ERROR;
  ESP_LOGV(TAG, "[%s] ATQA %02X%02X", this->name_, atqa[0], atqa[1]);

  for (uint8_t level = 1; level <= 3; level++) {
    uint8_t data[5];
    res = this->anticollision_level_(level, data);
    if (res != RfResult::OK)
      return res;
    uint8_t sak = 0;
    res = this->select_level_(level, data, &sak);
    if (res != RfResult::OK)
      return res;
    if (sak & 0x04) {
      // UID not complete: cascade tag 0x88 and three UID bytes
      if (data[0] != 0x88)
        return RfResult::RX_ERROR;
      uid.insert(uid.end(), data + 1, data + 4);
      if (!this->write_register_and_(REG_CRC_RX_CONFIG, 0xFFFFFFFE) ||
          !this->write_register_and_(REG_CRC_TX_CONFIG, 0xFFFFFFFE))
        return RfResult::FATAL;
      continue;
    }
    uid.insert(uid.end(), data, data + 4);
    ESP_LOGV(TAG, "[%s] SAK %02X", this->name_, sak);
    return RfResult::OK;
  }
  uid.clear();
  return RfResult::RX_ERROR;
}

static void merge_rx_uid(uint8_t *uid_cl, uint8_t known_bytes, uint8_t known_extra_bits, const uint8_t *rx,
                         size_t rx_count) {
  if (rx_count == 0)
    return;
  if (known_extra_bits > 0) {
    // split byte: keep the known low bits, take the received high bits
    uid_cl[known_bytes] = (uid_cl[known_bytes] & uint8_t((1u << known_extra_bits) - 1u)) |
                          (rx[0] & uint8_t(0xFFu << known_extra_bits));
  } else {
    uid_cl[known_bytes] = rx[0];
  }
  for (size_t i = 1; i < rx_count && known_bytes + i < 5; i++)
    uid_cl[known_bytes + i] = rx[i];
}

RfResult PN5180Component::anticollision_level_(uint8_t cascade_level, uint8_t level_data[5]) {
  const uint8_t sel = 0x93 + 2 * (cascade_level - 1);
  uint8_t uid_cl[5] = {0, 0, 0, 0, 0};  // four UID bytes and BCC of this level
  uint8_t known_bits = 0;
  uint8_t collisions = 0;

  while (known_bits < 40 && collisions < ISO14443A_MAX_COLLISIONS) {
    const uint8_t known_bytes = known_bits / 8;
    const uint8_t extra_bits = known_bits % 8;
    uint8_t cmd[8];
    cmd[0] = sel;
    cmd[1] = uint8_t(((known_bytes + 2) << 4) | extra_bits);  // NVB
    std::memcpy(cmd + 2, uid_cl, known_bytes);
    if (extra_bits > 0)
      cmd[2 + known_bytes] = uid_cl[known_bytes] & uint8_t((1u << extra_bits) - 1u);
    const size_t cmd_len = 2 + known_bytes + (extra_bits > 0 ? 1 : 0);

    // where the first received bit lands in the first FIFO byte
    if (extra_bits > 0 && !this->set_rx_align_(extra_bits))
      return RfResult::FATAL;
    uint8_t rx[8] = {0};
    size_t n = 0;
    uint32_t rx_status = 0;
    RfResult res = this->rf_exchange_(cmd, cmd_len, extra_bits, rx, sizeof(rx), &n, &rx_status,
                                      ISO14443A_FRAME_TIMEOUT_US);
    if (extra_bits > 0 && res != RfResult::FATAL && !this->set_rx_align_(0))
      return RfResult::FATAL;
    if (res == RfResult::FATAL || res == RfResult::TIMEOUT)
      return res;

    if (res == RfResult::COLLISION) {
      // RX_COLL_POS counts from the first FIFO byte, the RX_BIT_ALIGN offset included.
      const uint8_t coll_pos = (rx_status >> RX_STATUS_COLL_POS_SHIFT) & RX_STATUS_COLL_POS_MASK;
      merge_rx_uid(uid_cl, known_bytes, extra_bits, rx, n > 5 ? 5 : n);
      const uint8_t new_known = known_bytes * 8 + coll_pos;
      if (new_known < known_bits || new_known >= 40)
        return RfResult::RX_ERROR;
      known_bits = new_known;
      // Always take the card with a 1 at the collision bit: the choice is the same every scan, so with two cards
      // on one reader the same card keeps being reported instead of the two alternating.
      uid_cl[known_bits / 8] |= uint8_t(1u << (known_bits % 8));
      known_bits++;
      collisions++;
      continue;
    }
    // OK, or a parity/CRC error: the BCC decides
    if (n == 0 || n > 5 || known_bytes + n < 5)
      return RfResult::RX_ERROR;
    merge_rx_uid(uid_cl, known_bytes, extra_bits, rx, n);
    if ((uid_cl[0] ^ uid_cl[1] ^ uid_cl[2] ^ uid_cl[3]) != uid_cl[4])
      return RfResult::RX_ERROR;
    std::memcpy(level_data, uid_cl, 5);
    return RfResult::OK;
  }
  return RfResult::RX_ERROR;
}

RfResult PN5180Component::select_level_(uint8_t cascade_level, const uint8_t level_data[5], uint8_t *sak) {
  if (!this->write_register_or_(REG_CRC_RX_CONFIG, 0x01) || !this->write_register_or_(REG_CRC_TX_CONFIG, 0x01))
    return RfResult::FATAL;
  uint8_t cmd[7];
  cmd[0] = 0x93 + 2 * (cascade_level - 1);
  cmd[1] = 0x70;  // NVB: all 40 bits
  std::memcpy(cmd + 2, level_data, 5);
  size_t n = 0;
  RfResult res = this->rf_exchange_(cmd, sizeof(cmd), 0, sak, 1, &n, nullptr, ISO14443A_FRAME_TIMEOUT_US);
  if (res != RfResult::OK)
    return res;
  return n == 1 ? RfResult::OK : RfResult::RX_ERROR;
}

// -----------------------------------------------------------------------------------------------------
// ISO15693: single slot inventory; on a collision the mask grows one bit at a time
// -----------------------------------------------------------------------------------------------------

bool PN5180Component::send_15693_inventory_() {
  uint8_t cmd[12];
  size_t len = 0;
  cmd[len++] = 0x26;  // flags: inventory, one slot, high data rate
  cmd[len++] = 0x01;  // INVENTORY
  cmd[len++] = this->inv_mask_len_;
  for (uint8_t i = 0; i < (this->inv_mask_len_ + 7) / 8; i++)
    cmd[len++] = uint8_t(this->inv_mask_val_ >> (8 * i));
  this->inv_frames_++;
  this->inv_deadline_ms_ = millis() + ISO15693_ANSWER_TIMEOUT_MS;
  return this->start_transmit_(cmd, len, 0);
}

void PN5180Component::handle_15693_answer_() {
  uint32_t irq = 0;
  if (!this->read_register_(REG_IRQ_STATUS, &irq)) {
    this->fail_("ISO15693 IRQ status");
    return;
  }
  const bool done = irq & (IRQ_RX | IRQ_GENERAL_ERROR);
  if (!done && int32_t(millis() - this->inv_deadline_ms_) < 0)
    return;  // still waiting

  uint8_t rx[16];
  size_t n = 0;
  uint32_t rx_status = 0;
  RfResult res = this->finish_receive_(done ? irq : 0, rx, sizeof(rx), &n, &rx_status);
  if (res == RfResult::FATAL || !this->set_idle_()) {
    this->fail_("ISO15693 read");
    return;
  }

  if (res == RfResult::OK) {
    if (n >= 10 && (rx[0] & 0x01) == 0) {
      // flags, DSFID, UID least significant byte first; shown most significant first (E0 ...)
      std::vector<uint8_t> uid(rx + 2, rx + 10);
      std::reverse(uid.begin(), uid.end());
      this->protocol_done_(Protocol::ISO15693, uid);
    } else {
      this->protocol_done_(Protocol::NONE, {});
    }
    return;
  }

  bool resend = false;
  if (this->inv_frames_ < ISO15693_MAX_FRAMES) {
    if (res == RfResult::COLLISION) {
      // A collision without data is often noise: ask again before narrowing the mask.
      if ((n > 0 || this->inv_retries_ >= 2) && this->inv_mask_len_ < 64) {
        this->inv_mask_len_++;  // new mask bit = 0
        this->inv_retries_ = 0;
      } else {
        this->inv_retries_++;
      }
      resend = true;
    } else if (res == RfResult::RX_ERROR) {
      if (this->inv_retries_ < 2) {
        this->inv_retries_++;
        resend = true;
      }
    } else if (res == RfResult::TIMEOUT && this->inv_mask_len_ > 0) {
      // Nobody under the 0 branch: try the 1 branch.
      const uint64_t bit = uint64_t(1) << (this->inv_mask_len_ - 1);
      if ((this->inv_mask_val_ & bit) == 0) {
        this->inv_mask_val_ |= bit;
        this->inv_retries_ = 0;
        resend = true;
      }
    }
  }
  if (resend) {
    if (!this->send_15693_inventory_())
      this->fail_("ISO15693 inventory");
    return;
  }
  this->protocol_done_(Protocol::NONE, {});
}

}  // namespace esphome::pn5180
