#pragma once

/// @file alfea_domovoi_runtime.h
/// @brief ESPHome adapter for the Domovoi Alféa Transactional/Lab firmware profile.

#include "alfea_radio_core.h"
#include "hub_core.h"

#include "esphome/core/preferences.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace esphome::home_io_control::alfea {

enum class RuntimeMode : uint8_t { TRANSACTIONAL, LAB };
enum class DisplayLanguage : uint8_t { EN, PL, RU };
enum class IdentityState : uint8_t { UNCONFIGURED, READY, DISCOVERING, CANDIDATE, SAVE_FAILED };

class DomovoiRuntime {
 public:
  void setup(IOHomeControlComponent *hub, const std::string &lab_key_hex);

  [[nodiscard]] RuntimeMode mode() const { return mode_; }
  [[nodiscard]] const char *mode_name() const;
  [[nodiscard]] DisplayLanguage display_language() const { return display_language_; }
  [[nodiscard]] const char *display_language_name() const;
  bool set_display_language(const std::string &language);
  [[nodiscard]] bool setup_complete() const { return setup_complete_; }
  [[nodiscard]] bool radio_ready() const;
  [[nodiscard]] bool radio_busy() const;
  [[nodiscard]] bool a59_seen() const { return a59_seen_; }
  [[nodiscard]] bool pump_seen() const { return pump_seen_; }
  [[nodiscard]] bool a59_rx_pulse_visible(uint32_t now_ms) const;
  [[nodiscard]] bool pump_rx_pulse_visible(uint32_t now_ms) const;
  [[nodiscard]] uint8_t home_screen(uint32_t now_ms) const;
  [[nodiscard]] bool recent_transaction_error(uint32_t now_ms) const;

  [[nodiscard]] bool status_led_enabled() const { return status_led_enabled_; }
  [[nodiscard]] bool rotated() const { return rotated_; }
  bool set_rotated(bool enabled);
  bool set_status_led_enabled(bool enabled);

  [[nodiscard]] IdentityState identity_state() const { return identity_state_; }
  [[nodiscard]] const char *identity_state_name() const;
  [[nodiscard]] bool identity_configured() const { return identity_.valid(); }
  [[nodiscard]] const InstallationIdentity &identity() const { return identity_; }
  [[nodiscard]] const InstallationIdentity &candidate_identity() const { return discovery_.candidate(); }
  bool identity_initialize(const std::string &request_id, const std::string &a59_id, const std::string &pump_id);
  bool identity_confirm(const std::string &request_id);
  void identity_cancel(const std::string &request_id);
  void tick(uint32_t now_ms);
  [[nodiscard]] uint32_t identity_remaining_ms(uint32_t now_ms) const { return discovery_.remaining_ms(now_ms); }
  void button_pressed(uint32_t now_ms);
  void button_released(uint32_t now_ms);
  [[nodiscard]] bool settings_open() const { return settings_open_; }
  [[nodiscard]] uint8_t settings_selection() const { return settings_selection_; }

  void transaction_read(const std::string &request_id, uint16_t offset, uint16_t max_bytes);
  void transaction_write(const std::string &request_id, uint16_t offset, const std::string &value_hex);
  void transaction_empty_write(const std::string &request_id, uint16_t offset, uint16_t declared_length);
  void transaction_status(const std::string &request_id) const;

  void lab_begin_unlock();
  bool lab_complete_unlock(const std::string &proof_hex);
  [[nodiscard]] bool lab_unlocked() const { return mode_ == RuntimeMode::LAB; }
  void lab_session(const std::string &request_id, const std::string &plan_hex);
  void lab_tx(const std::string &request_id, int32_t frequency, int32_t preamble, const std::string &frame_hex);
  void lab_listen_fixed(int32_t frequency);
  void lab_listen_scan();
  void drain_lab_fixed();
  [[nodiscard]] bool lab_fixed_frequency() const { return lab_fixed_frequency_; }
  [[nodiscard]] uint32_t lab_frequency_hz() const { return lab_frequency_hz_; }

  void log_device_status() const;

 private:
  struct IdentityRecord {
    uint32_t magic{0};
    uint8_t version{0};
    uint8_t reserved[3]{};
    uint32_t generation{0};
    uint8_t a59_node_id[NODE_ID_SIZE]{};
    uint8_t pump_node_id[NODE_ID_SIZE]{};
    uint32_t checksum{0};
  };

  struct LastTransaction {
    bool present{false};
    std::string request_id;
    IOHomeControlComponent::RemoteModemSessionOutcome outcome{
        IOHomeControlComponent::RemoteModemSessionOutcome::INVALID_PLAN};
    uint8_t completed_steps{0};
    uint8_t failed_step{0};
    uint16_t data_len{0};
    std::array<uint8_t, IOHomeControlComponent::REMOTE_MODEM_SESSION_MAX_DATA> data{};
  };

  IOHomeControlComponent *hub_{nullptr};
  RuntimeMode mode_{RuntimeMode::TRANSACTIONAL};
  DisplayLanguage display_language_{DisplayLanguage::EN};
  IdentityState identity_state_{IdentityState::UNCONFIGURED};
  InstallationIdentity identity_{};
  DerogationIdentityDiscovery discovery_{};
  ESPPreferenceObject identity_slots_[2]{};
  ESPPreferenceObject display_language_pref_{};
  ESPPreferenceObject status_led_pref_{};
  ESPPreferenceObject rotation_pref_{};
  int8_t active_identity_slot_{-1};
  uint32_t active_generation_{0};
  LastTransaction last_transaction_{};
  std::array<uint8_t, 32> lab_key_{};
  bool lab_key_valid_{false};
  std::array<uint8_t, 16> lab_nonce_{};
  bool lab_nonce_active_{false};
  uint32_t lab_nonce_created_ms_{0};
  bool button_down_{false};
  uint32_t button_pressed_ms_{0};
  bool pending_short_press_{false};
  uint32_t pending_short_press_ms_{0};
  bool settings_open_{false};
  uint8_t settings_selection_{0};
  uint32_t settings_last_activity_ms_{0};
  bool status_led_enabled_{true};
  bool rotated_{false};
  bool setup_complete_{false};
  bool a59_seen_{false};
  bool pump_seen_{false};
  uint32_t last_a59_rx_ms_{0};
  uint32_t last_pump_rx_ms_{0};
  uint32_t home_screen_epoch_ms_{0};
  uint32_t transaction_error_until_ms_{0};
  bool lab_fixed_frequency_{false};
  uint32_t lab_frequency_hz_{RADIO_FREQUENCY};

  void observe_frame_(const IoFrame &frame, uint32_t now_ms);
  bool commit_identity_(const InstallationIdentity &identity);
  void load_identity_();
  static bool valid_record_(const IdentityRecord &record);
  static uint32_t record_checksum_(const IdentityRecord &record);
  static bool parse_node_id_(const std::string &text, std::array<uint8_t, NODE_ID_SIZE> &out);
  static bool parse_hex_(const std::string &text, std::vector<uint8_t> &out, size_t max_bytes);
  static std::string node_id_text_(const std::array<uint8_t, NODE_ID_SIZE> &value);
  void execute_plan_(const std::string &request_id, const TransactionPlan &plan, uint16_t maximum_read_bytes = 0);
  void log_transaction_(const LastTransaction &transaction) const;
  void apply_short_press_(uint32_t now_ms);
  void activate_settings_item_(uint32_t now_ms);
  void close_settings_();
  void reset_home_screen_(uint32_t now_ms);
  void cycle_display_language_();
};

DomovoiRuntime &domovoi_runtime();

}  // namespace esphome::home_io_control::alfea
