#pragma once

// PN5180 NFC frontend for ESPHome: reads only the UID of ISO14443A and ISO15693 cards.
//
// Several readers can share one SPI bus. Every reader has its own NSS (cs_pin), BUSY and RST line.
// Only one reader at a time has its RF field switched on: the readers take turns (a static token),
// which keeps the fields of neighbouring antennas from disturbing each other.
//
// The work is split into short steps run from loop(): no step waits for the PN5180 for more than a
// few milliseconds. The long waits (LOAD_RF_CONFIG, RF_ON, the field guard time, the ISO15693
// answer, the reset and boot) are states that loop() checks again on its next pass.
//
// The protocol sequences follow the NXP PN5180 datasheet and the MIT licensed ESP-IDF driver
// https://github.com/jef-sure/esp32-component-pn5180 (Anton Petrusevich).

#include <array>
#include <string>
#include <vector>

#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/components/spi/spi.h"

#ifdef USE_TEXT_SENSOR
#include "esphome/components/text_sensor/text_sensor.h"
#endif
#ifdef USE_BINARY_SENSOR
#include "esphome/components/binary_sensor/binary_sensor.h"
#endif

namespace esphome::pn5180 {

/// Card protocol that answered.
enum class Protocol : uint8_t {
  NONE = 0,
  ISO14443A = 1,
  ISO15693 = 2,
};

const char *protocol_to_string(Protocol protocol);

/// Compares two UIDs written as hex, ignoring case and separators: "23-5c-db-13" equals "235CDB13".
/// An empty UID never equals anything.
bool uid_equals(const std::string &a, const std::string &b);

/// Result of one RF exchange.
enum class RfResult : uint8_t {
  OK,         ///< frame received without error
  TIMEOUT,    ///< nothing received: no card
  COLLISION,  ///< several cards answered at once
  RX_ERROR,   ///< CRC, parity or protocol error
  FATAL,      ///< the PN5180 itself did not respond correctly (SPI / BUSY problem)
};

class PN5180Trigger : public Trigger<std::string> {};

#ifdef USE_BINARY_SENSOR
/// "Card present" binary sensor; with a UID set, only that card turns it on.
class PN5180BinarySensor : public binary_sensor::BinarySensor {
 public:
  void set_uid(const std::vector<uint8_t> &uid) { this->uid_ = uid; }
  /// Called with the UID of the card in the field, or an empty vector when there is none.
  void process(const std::vector<uint8_t> &uid);

 protected:
  std::vector<uint8_t> uid_;
};
#endif

class PN5180Component : public Component,
                        public spi::SPIDevice<spi::BIT_ORDER_MSB_FIRST, spi::CLOCK_POLARITY_LOW,
                                              spi::CLOCK_PHASE_LEADING, spi::DATA_RATE_2MHZ> {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::DATA; }

  void set_busy_pin(GPIOPin *pin) { this->busy_pin_ = pin; }
  void set_reset_pin(GPIOPin *pin) { this->reset_pin_ = pin; }
  void set_scan_interval(uint32_t ms) { this->scan_interval_ = ms; }
  void set_clear_after(uint32_t ms) { this->clear_after_ = ms; }
  void set_iso14443a(bool enable) { this->iso14443a_enabled_ = enable; }
  void set_iso15693(bool enable) { this->iso15693_enabled_ = enable; }
  void set_uid_separator(const std::string &sep) { this->uid_separator_ = sep; }
  void set_reader_name(const char *name) { this->name_ = name; }

#ifdef USE_TEXT_SENSOR
  void set_uid_text_sensor(text_sensor::TextSensor *sensor) { this->uid_text_sensor_ = sensor; }
  void set_protocol_text_sensor(text_sensor::TextSensor *sensor) { this->protocol_text_sensor_ = sensor; }
#endif
#ifdef USE_BINARY_SENSOR
  void register_binary_sensor(PN5180BinarySensor *sensor) { this->binary_sensors_.push_back(sensor); }
#endif
  void register_ontag_trigger(PN5180Trigger *trig) { this->triggers_ontag_.push_back(trig); }
  void register_ontagremoved_trigger(PN5180Trigger *trig) { this->triggers_ontagremoved_.push_back(trig); }

  /// UID of the card in the field, empty when there is none.
  const std::vector<uint8_t> &current_uid() const { return this->current_uid_; }
  /// UID as the text sensor shows it.
  std::string format_uid(const std::vector<uint8_t> &uid) const;
  /// True while a card lies on the reader and its UID equals `expected` (hex, case and separators ignored).
  bool card_matches(const std::string &expected) const {
    return !this->current_uid_.empty() && uid_equals(this->format_uid(this->current_uid_), expected);
  }
  /// Force a hardware reset of the reader (for example from a button in Home Assistant).
  void request_reset();

 protected:
  enum class State : uint8_t {
    RESET_HOLD,         // RST low
    RESET_BOOT,         // RST high, waiting for the boot to finish
    BACKOFF,            // waiting before the next reset attempt
    IDLE,               // field off, waiting for the next scan
    WAIT_LOAD_CONFIG,   // LOAD_RF_CONFIG sent, waiting for BUSY low
    WAIT_RF_ON,         // RF_ON sent, waiting for BUSY low
    GUARD,              // field on, cards are powering up
    WAIT_15693_ANSWER,  // ISO15693 inventory sent, waiting for the answer
    WAIT_RF_OFF,        // RF_OFF sent, waiting for BUSY low
  };

  // ---- low level SPI (bounded busy waits) ----
  bool wait_busy_(bool level, uint32_t timeout_us);
  bool frame_(uint8_t *data, size_t len);
  bool transceive_(const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len);
  bool send_async_(const uint8_t *tx, size_t tx_len, uint32_t timeout_ms);
  bool write_register_(uint8_t reg, uint32_t value);
  bool write_register_or_(uint8_t reg, uint32_t mask);
  bool write_register_and_(uint8_t reg, uint32_t mask);
  bool read_register_(uint8_t reg, uint32_t *value);
  bool read_eeprom_(uint8_t addr, uint8_t *buffer, uint8_t len);
  bool clear_irqs_() { return this->write_register_(0x03, 0xFFFFFFFF); }
  bool set_idle_();

  // ---- RF ----
  bool start_transmit_(const uint8_t *tx, size_t tx_len, uint8_t valid_bits);
  RfResult finish_receive_(uint32_t irq, uint8_t *rx, size_t rx_size, size_t *rx_len, uint32_t *rx_status);
  RfResult rf_exchange_(const uint8_t *tx, size_t tx_len, uint8_t valid_bits, uint8_t *rx, size_t rx_size,
                        size_t *rx_len, uint32_t *rx_status, uint32_t timeout_us);

  // ---- ISO14443A (synchronous: every frame is answered in well under a millisecond) ----
  RfResult poll_14443a_(std::vector<uint8_t> &uid);
  RfResult anticollision_level_(uint8_t cascade_level, uint8_t level_data[5]);
  RfResult select_level_(uint8_t cascade_level, const uint8_t level_data[5], uint8_t *sak);
  bool set_rx_align_(uint8_t align);

  // ---- ISO15693 (asynchronous: the answer takes about 6 ms) ----
  bool send_15693_inventory_();
  void handle_15693_answer_();

  void step_();
  void log_stats_();

  // ---- scan cycle ----
  void start_cycle_();
  void start_protocol_();
  void protocol_done_(Protocol found, const std::vector<uint8_t> &uid);
  void end_cycle_();
  void fail_(const char *what);
  void start_reset_();
  bool finish_boot_();
  void set_state_(State state, uint32_t wait_ms = 0);
  void process_scan_result_(bool error);
  void publish_card_(const std::vector<uint8_t> &uid, Protocol protocol);
  bool release_token_();

  GPIOPin *busy_pin_{nullptr};
  GPIOPin *reset_pin_{nullptr};
  uint32_t scan_interval_{200};
  uint32_t clear_after_{1000};
  bool iso14443a_enabled_{true};
  bool iso15693_enabled_{true};
  std::string uid_separator_;
  const char *name_{"pn5180"};

#ifdef USE_TEXT_SENSOR
  text_sensor::TextSensor *uid_text_sensor_{nullptr};
  text_sensor::TextSensor *protocol_text_sensor_{nullptr};
#endif
#ifdef USE_BINARY_SENSOR
  std::vector<PN5180BinarySensor *> binary_sensors_;
#endif
  std::vector<PN5180Trigger *> triggers_ontag_;
  std::vector<PN5180Trigger *> triggers_ontagremoved_;

  State state_{State::RESET_HOLD};
  uint32_t state_since_{0};
  uint32_t state_wait_ms_{0};
  uint32_t busy_deadline_ms_{0};
  uint32_t last_cycle_start_{0};
  bool first_cycle_{true};

  // protocol order within one cycle; the protocol that found the last card goes first
  std::array<Protocol, 2> order_{Protocol::ISO14443A, Protocol::ISO15693};
  uint8_t order_count_{0};
  uint8_t order_index_{0};
  Protocol last_found_protocol_{Protocol::NONE};

  // result of the running cycle
  Protocol cycle_protocol_{Protocol::NONE};
  std::vector<uint8_t> cycle_uid_;

  // ISO15693 single slot inventory with mask descent
  uint8_t inv_mask_len_{0};
  uint64_t inv_mask_val_{0};
  uint8_t inv_frames_{0};
  uint8_t inv_retries_{0};
  uint32_t inv_deadline_ms_{0};

  // card presence
  std::vector<uint8_t> current_uid_;
  Protocol current_protocol_{Protocol::NONE};
  uint32_t last_seen_{0};

  // health
  uint16_t firmware_version_{0};
  uint16_t product_version_{0};
  uint16_t eeprom_version_{0};
  uint8_t reset_attempts_{0};
  uint32_t error_count_{0};
  uint32_t reset_count_{0};
  bool reset_requested_{false};
  bool online_{false};

  // statistics (DEBUG log every 30 s)
  uint32_t stats_since_{0};
  uint32_t stat_cycles_{0};
  uint32_t stat_cycle_us_sum_{0};
  uint32_t stat_cycle_us_max_{0};
  uint32_t stat_loop_us_max_{0};
  uint8_t stat_loop_max_state_{0};
  uint32_t stat_errors_{0};
  uint32_t cycle_start_us_{0};

  HighFrequencyLoopRequester high_freq_;

  /// The reader whose RF field may be on; nullptr when every field is off.
  static PN5180Component *rf_owner_;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
};

}  // namespace esphome::pn5180
