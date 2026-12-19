/// @file alfea_domovoi_runtime.cpp
/// @brief ESPHome persistence, mode gate and typed API adapter for Atlantic Alféa.

#include "alfea_domovoi_runtime.h"

#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

#ifdef ESP_PLATFORM
#include <esp_random.h>
#include <sodium/crypto_hash_sha256.h>
#endif

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>

namespace esphome::home_io_control::alfea {

namespace {

constexpr const char *const TAG = "alfea.runtime";
constexpr uint32_t IDENTITY_MAGIC = 0x414C4645;  // ALFE
constexpr uint8_t IDENTITY_VERSION = 1;
constexpr uint32_t IDENTITY_SLOT_A_KEY = 0xA1FEA001;
constexpr uint32_t IDENTITY_SLOT_B_KEY = 0xA1FEA002;
constexpr uint32_t DISPLAY_LANGUAGE_KEY = 0xA1FEA010;
constexpr uint32_t ROTATION_KEY = 0xA1FEA012;
constexpr uint32_t STATUS_LED_KEY = 0xA1FEA011;
constexpr uint32_t LAB_NONCE_LIFETIME_MS = 60000;
constexpr uint32_t SETTINGS_TIMEOUT_MS = 30000;
constexpr uint32_t TRANSACTION_ERROR_VISIBLE_MS = 10000;
constexpr uint32_t RX_ICON_PULSE_MS = 1200;
constexpr uint32_t RX_ICON_BLINK_HALF_PERIOD_MS = 150;
constexpr uint32_t HOME_SCREEN_PERIOD_MS = 5000;
constexpr const char *const LAB_TRANSCRIPT = "alfea-lab-unlock-v1";

uint32_t crc32(const uint8_t *data, size_t size) {
  uint32_t crc = 0xFFFFFFFFU;
  for (size_t index = 0; index < size; ++index) {
    crc ^= data[index];
    for (uint8_t bit = 0; bit < 8; ++bit)
      crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
  }
  return ~crc;
}

bool valid_request_id(const std::string &request_id) {
  if (request_id.empty() || request_id.size() > 32)
    return false;
  return std::all_of(request_id.begin(), request_id.end(), [](char value) {
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
           (value >= '0' && value <= '9') || value == '-' || value == '_';
  });
}

char hex_digit(uint8_t value) { return value < 10 ? static_cast<char>('0' + value) : static_cast<char>('A' + value - 10); }

}  // namespace

DomovoiRuntime &domovoi_runtime() {
  static DomovoiRuntime runtime;
  return runtime;
}

void DomovoiRuntime::setup(IOHomeControlComponent *hub, const std::string &lab_key_hex) {
  setup_complete_ = false;
  hub_ = hub;
  mode_ = RuntimeMode::TRANSACTIONAL;
  lab_nonce_active_ = false;
  identity_slots_[0] = global_preferences->make_preference<IdentityRecord>(IDENTITY_SLOT_A_KEY);
  identity_slots_[1] = global_preferences->make_preference<IdentityRecord>(IDENTITY_SLOT_B_KEY);
  display_language_pref_ = global_preferences->make_preference<uint8_t>(DISPLAY_LANGUAGE_KEY);
  rotation_pref_ = global_preferences->make_preference<uint8_t>(ROTATION_KEY);
  status_led_pref_ = global_preferences->make_preference<uint8_t>(STATUS_LED_KEY);
  load_identity_();

  uint8_t stored_language = static_cast<uint8_t>(DisplayLanguage::EN);
  if (display_language_pref_.load(&stored_language) && stored_language <= static_cast<uint8_t>(DisplayLanguage::RU))
    display_language_ = static_cast<DisplayLanguage>(stored_language);
  else
    display_language_ = DisplayLanguage::EN;

  uint8_t stored_led = 1;
  uint8_t stored_rotation = 0;
  rotated_ = rotation_pref_.load(&stored_rotation) && stored_rotation == 1;
  status_led_enabled_ = !status_led_pref_.load(&stored_led) || stored_led != 0;
  settings_open_ = false;
  a59_seen_ = false;
  pump_seen_ = false;
  last_a59_rx_ms_ = 0;
  last_pump_rx_ms_ = 0;
  home_screen_epoch_ms_ = millis();
  transaction_error_until_ms_ = 0;

  std::vector<uint8_t> decoded_key;
  lab_key_valid_ = parse_hex_(lab_key_hex, decoded_key, lab_key_.size()) && decoded_key.size() == lab_key_.size();
  if (lab_key_valid_)
    std::copy(decoded_key.begin(), decoded_key.end(), lab_key_.begin());
  else
    ESP_LOGE(TAG, "Lab credential is absent or malformed; Lab unlock disabled");

  if (hub_ != nullptr)
    hub_->set_alfea_frame_observer([this](const IoFrame &frame, uint32_t now_ms) { this->observe_frame_(frame, now_ms); });
  setup_complete_ = true;
  ESP_LOGI(TAG, "boot mode=TRANSACTIONAL identity=%s language=%s status_led=%s", identity_state_name(),
           display_language_name(), status_led_enabled_ ? "on" : "off");
}

const char *DomovoiRuntime::mode_name() const { return mode_ == RuntimeMode::LAB ? "LAB" : "TRANSACTIONAL"; }

bool DomovoiRuntime::a59_rx_pulse_visible(uint32_t now_ms) const {
  if (last_a59_rx_ms_ == 0 || now_ms - last_a59_rx_ms_ >= RX_ICON_PULSE_MS)
    return true;
  return ((now_ms - last_a59_rx_ms_) / RX_ICON_BLINK_HALF_PERIOD_MS) % 2U != 0;
}

bool DomovoiRuntime::pump_rx_pulse_visible(uint32_t now_ms) const {
  if (last_pump_rx_ms_ == 0 || now_ms - last_pump_rx_ms_ >= RX_ICON_PULSE_MS)
    return true;
  return ((now_ms - last_pump_rx_ms_) / RX_ICON_BLINK_HALF_PERIOD_MS) % 2U != 0;
}

uint8_t DomovoiRuntime::home_screen(uint32_t now_ms) const {
  return static_cast<uint8_t>(((now_ms - home_screen_epoch_ms_) / HOME_SCREEN_PERIOD_MS) & 1U);
}

const char *DomovoiRuntime::display_language_name() const {
  switch (display_language_) {
    case DisplayLanguage::EN:
      return "EN";
    case DisplayLanguage::PL:
      return "PL";
    case DisplayLanguage::RU:
      return "RU";
  }
  return "EN";
}

const char *DomovoiRuntime::identity_state_name() const {
  switch (identity_state_) {
    case IdentityState::UNCONFIGURED:
      return "unconfigured";
    case IdentityState::READY:
      return "ready";
    case IdentityState::DISCOVERING:
      return "discovering";
    case IdentityState::CANDIDATE:
      return "candidate";
    case IdentityState::SAVE_FAILED:
      return "save_failed";
  }
  return "unknown";
}

bool DomovoiRuntime::set_display_language(const std::string &language) {
  DisplayLanguage selected;
  if (language == "EN" || language == "en")
    selected = DisplayLanguage::EN;
  else if (language == "PL" || language == "pl")
    selected = DisplayLanguage::PL;
  else if (language == "RU" || language == "ru")
    selected = DisplayLanguage::RU;
  else
    return false;
  const uint8_t stored = static_cast<uint8_t>(selected);
  if (!display_language_pref_.save(&stored) || !global_preferences->sync())
    return false;
  display_language_ = selected;
  ESP_LOGI(TAG, "display language=%s", display_language_name());
  return true;
}

bool DomovoiRuntime::set_status_led_enabled(bool enabled) {
  const uint8_t stored = enabled ? 1 : 0;
  if (!status_led_pref_.save(&stored) || !global_preferences->sync())
    return false;
  status_led_enabled_ = enabled;
  ESP_LOGI(TAG, "status LED=%s", enabled ? "on" : "off");
  return true;
}

bool DomovoiRuntime::set_rotated(bool enabled) {
  const uint8_t stored = enabled ? 1 : 0;
  if (!rotation_pref_.save(&stored) || !global_preferences->sync()) {
    ESP_LOGE(TAG, "display rotation=save_failed");
    return false;
  }
  rotated_ = enabled;
  ESP_LOGI(TAG, "display rotation=%s", rotated_ ? "on" : "off");
  return true;
}

bool DomovoiRuntime::radio_ready() const {
  return setup_complete_ && hub_ != nullptr && !hub_->is_failed() && hub_->get_radio() != nullptr;
}

bool DomovoiRuntime::radio_busy() const { return hub_ != nullptr && hub_->remote_radio_busy(); }

bool DomovoiRuntime::recent_transaction_error(uint32_t now_ms) const {
  return transaction_error_until_ms_ != 0 && static_cast<int32_t>(transaction_error_until_ms_ - now_ms) > 0;
}

bool DomovoiRuntime::parse_node_id_(const std::string &text, std::array<uint8_t, NODE_ID_SIZE> &out) {
  std::vector<uint8_t> decoded;
  if (!parse_hex_(text, decoded, NODE_ID_SIZE) || decoded.size() != NODE_ID_SIZE)
    return false;
  std::copy(decoded.begin(), decoded.end(), out.begin());
  return true;
}

bool DomovoiRuntime::parse_hex_(const std::string &text, std::vector<uint8_t> &out, size_t max_bytes) {
  if (text.empty() || (text.size() & 1U) != 0 || text.size() > max_bytes * 2U)
    return false;
  auto nibble = [](char value) -> int {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
  };
  out.clear();
  out.reserve(text.size() / 2U);
  for (size_t index = 0; index < text.size(); index += 2) {
    const int high = nibble(text[index]);
    const int low = nibble(text[index + 1]);
    if (high < 0 || low < 0) {
      out.clear();
      return false;
    }
    out.push_back(static_cast<uint8_t>((high << 4) | low));
  }
  return true;
}

std::string DomovoiRuntime::node_id_text_(const std::array<uint8_t, NODE_ID_SIZE> &value) {
  std::string result(2 * NODE_ID_SIZE, '0');
  for (size_t index = 0; index < value.size(); ++index) {
    result[index * 2] = hex_digit(value[index] >> 4);
    result[index * 2 + 1] = hex_digit(value[index] & 0x0F);
  }
  return result;
}

uint32_t DomovoiRuntime::record_checksum_(const IdentityRecord &record) {
  return crc32(reinterpret_cast<const uint8_t *>(&record), offsetof(IdentityRecord, checksum));
}

bool DomovoiRuntime::valid_record_(const IdentityRecord &record) {
  if (record.magic != IDENTITY_MAGIC || record.version != IDENTITY_VERSION || record.checksum != record_checksum_(record))
    return false;
  InstallationIdentity identity;
  std::copy(record.a59_node_id, record.a59_node_id + NODE_ID_SIZE, identity.a59_node_id.begin());
  std::copy(record.pump_node_id, record.pump_node_id + NODE_ID_SIZE, identity.pump_node_id.begin());
  return identity.valid();
}

void DomovoiRuntime::load_identity_() {
  IdentityRecord records[2]{};
  const bool valid_a = identity_slots_[0].load(&records[0]) && valid_record_(records[0]);
  const bool valid_b = identity_slots_[1].load(&records[1]) && valid_record_(records[1]);
  if (!valid_a && !valid_b) {
    identity_ = {};
    active_identity_slot_ = -1;
    active_generation_ = 0;
    identity_state_ = IdentityState::UNCONFIGURED;
    return;
  }
  active_identity_slot_ = valid_b && (!valid_a || records[1].generation > records[0].generation) ? 1 : 0;
  const IdentityRecord &selected = records[active_identity_slot_];
  active_generation_ = selected.generation;
  std::copy(selected.a59_node_id, selected.a59_node_id + NODE_ID_SIZE, identity_.a59_node_id.begin());
  std::copy(selected.pump_node_id, selected.pump_node_id + NODE_ID_SIZE, identity_.pump_node_id.begin());
  identity_state_ = IdentityState::READY;
}

bool DomovoiRuntime::commit_identity_(const InstallationIdentity &identity) {
  if (!identity.valid())
    return false;
  const int8_t target_slot = active_identity_slot_ == 0 ? 1 : 0;
  IdentityRecord record{};
  record.magic = IDENTITY_MAGIC;
  record.version = IDENTITY_VERSION;
  record.generation = active_generation_ + 1;
  std::copy(identity.a59_node_id.begin(), identity.a59_node_id.end(), record.a59_node_id);
  std::copy(identity.pump_node_id.begin(), identity.pump_node_id.end(), record.pump_node_id);
  record.checksum = record_checksum_(record);
  if (!identity_slots_[target_slot].save(&record) || !global_preferences->sync())
    return false;
  IdentityRecord verified{};
  if (!identity_slots_[target_slot].load(&verified) || !valid_record_(verified) || verified.generation != record.generation ||
      std::memcmp(&verified, &record, sizeof(record)) != 0)
    return false;
  identity_ = identity;
  active_identity_slot_ = target_slot;
  active_generation_ = record.generation;
  identity_state_ = IdentityState::READY;
  a59_seen_ = false;
  pump_seen_ = false;
  return true;
}

bool DomovoiRuntime::identity_initialize(const std::string &request_id, const std::string &a59_id,
                                         const std::string &pump_id) {
  if (!valid_request_id(request_id) || (a59_id.empty() != pump_id.empty())) {
    ESP_LOGE(TAG, "identity request=%s result=invalid_arguments", request_id.c_str());
    return false;
  }
  if (a59_id.empty()) {
    discovery_.start(millis());
    identity_state_ = IdentityState::DISCOVERING;
    ESP_LOGI(TAG, "identity request=%s result=discovering window_ms=30000", request_id.c_str());
    return true;
  }
  InstallationIdentity candidate;
  if (!parse_node_id_(a59_id, candidate.a59_node_id) || !parse_node_id_(pump_id, candidate.pump_node_id) ||
      !candidate.valid()) {
    ESP_LOGE(TAG, "identity request=%s result=invalid_identity", request_id.c_str());
    return false;
  }
  const bool saved = commit_identity_(candidate);
  ESP_LOGI(TAG, "identity request=%s result=%s a59=%s pump=%s", request_id.c_str(), saved ? "saved" : "save_failed",
           node_id_text_(candidate.a59_node_id).c_str(), node_id_text_(candidate.pump_node_id).c_str());
  if (!saved)
    identity_state_ = IdentityState::SAVE_FAILED;
  return saved;
}

bool DomovoiRuntime::identity_confirm(const std::string &request_id) {
  if (!valid_request_id(request_id) || identity_state_ != IdentityState::CANDIDATE || !discovery_.candidate_ready())
    return false;
  const InstallationIdentity candidate = discovery_.candidate();
  const bool saved = commit_identity_(candidate);
  discovery_.cancel();
  if (!saved)
    identity_state_ = IdentityState::SAVE_FAILED;
  reset_home_screen_(millis());
  ESP_LOGI(TAG, "identity request=%s result=%s a59=%s pump=%s", request_id.c_str(), saved ? "saved" : "save_failed",
           node_id_text_(candidate.a59_node_id).c_str(), node_id_text_(candidate.pump_node_id).c_str());
  return saved;
}

void DomovoiRuntime::identity_cancel(const std::string &request_id) {
  discovery_.cancel();
  identity_state_ = identity_.valid() ? IdentityState::READY : IdentityState::UNCONFIGURED;
  reset_home_screen_(millis());
  ESP_LOGI(TAG, "identity request=%s result=cancelled", request_id.c_str());
}

void DomovoiRuntime::observe_frame_(const IoFrame &frame, uint32_t now_ms) {
  if (identity_.valid()) {
    const auto matches = [](const uint8_t node[NODE_ID_SIZE],
                            const std::array<uint8_t, NODE_ID_SIZE> &expected) {
      return std::equal(expected.begin(), expected.end(), node);
    };
    const bool a59_source = matches(frame.src, identity_.a59_node_id);
    const bool pump_source = matches(frame.src, identity_.pump_node_id);
    a59_seen_ = a59_seen_ || a59_source || matches(frame.dst, identity_.a59_node_id);
    pump_seen_ = pump_seen_ || pump_source || matches(frame.dst, identity_.pump_node_id);
    if (a59_source)
      last_a59_rx_ms_ = now_ms == 0 ? 1 : now_ms;
    if (pump_source)
      last_pump_rx_ms_ = now_ms == 0 ? 1 : now_ms;
  }
  if (identity_state_ != IdentityState::DISCOVERING)
    return;
  const DiscoveryOutcome outcome = discovery_.observe(frame, now_ms);
  if (outcome == DiscoveryOutcome::CANDIDATE_READY) {
    identity_state_ = IdentityState::CANDIDATE;
    ESP_LOGI(TAG, "identity candidate a59=%s pump=%s confirmation=required",
             node_id_text_(discovery_.candidate().a59_node_id).c_str(),
             node_id_text_(discovery_.candidate().pump_node_id).c_str());
  }
}

void DomovoiRuntime::tick(uint32_t now_ms) {
  if (identity_state_ == IdentityState::DISCOVERING && discovery_.remaining_ms(now_ms) == 0) {
    discovery_.tick(now_ms);
    identity_state_ = identity_.valid() ? IdentityState::READY : IdentityState::UNCONFIGURED;
    reset_home_screen_(now_ms);
    ESP_LOGI(TAG, "identity result=timeout changed=false");
  }
  if (lab_nonce_active_ && now_ms - lab_nonce_created_ms_ >= LAB_NONCE_LIFETIME_MS)
    lab_nonce_active_ = false;
  if (pending_short_press_ && now_ms - pending_short_press_ms_ >= 450) {
    pending_short_press_ = false;
    apply_short_press_(now_ms);
  }
  if (settings_open_ && now_ms - settings_last_activity_ms_ >= SETTINGS_TIMEOUT_MS)
    close_settings_();
}

void DomovoiRuntime::button_pressed(uint32_t now_ms) {
  if (button_down_)
    return;
  button_down_ = true;
  button_pressed_ms_ = now_ms;
  if (settings_open_)
    settings_last_activity_ms_ = now_ms;
}

void DomovoiRuntime::button_released(uint32_t now_ms) {
  if (!button_down_)
    return;
  button_down_ = false;
  const uint32_t held_ms = now_ms - button_pressed_ms_;
  if (identity_state_ == IdentityState::CANDIDATE && held_ms >= 3000) {
    pending_short_press_ = false;
    identity_confirm("button");
    return;
  }
  if (settings_open_ && held_ms >= 2000) {
    pending_short_press_ = false;
    close_settings_();
    return;
  }
  if (identity_state_ != IdentityState::CANDIDATE && held_ms >= 5000) {
    pending_short_press_ = false;
    identity_initialize("button", "", "");
    return;
  }
  if (held_ms > 800)
    return;
  if (identity_state_ == IdentityState::DISCOVERING || identity_state_ == IdentityState::CANDIDATE) {
    pending_short_press_ = false;
    identity_cancel("button");
    return;
  }
  if (pending_short_press_ && now_ms - pending_short_press_ms_ <= 450) {
    pending_short_press_ = false;
    if (settings_open_)
      activate_settings_item_(now_ms);
    else
      apply_short_press_(now_ms);
    return;
  }
  pending_short_press_ = true;
  pending_short_press_ms_ = now_ms;
}

void DomovoiRuntime::apply_short_press_(uint32_t now_ms) {
  if (!settings_open_) {
    settings_open_ = true;
    settings_selection_ = 0;
  } else {
    settings_selection_ = static_cast<uint8_t>((settings_selection_ + 1) % 5);
  }
  settings_last_activity_ms_ = now_ms;
}

void DomovoiRuntime::activate_settings_item_(uint32_t now_ms) {
  settings_last_activity_ms_ = now_ms;
  switch (settings_selection_) {
    case 0:
      cycle_display_language_();
      break;
    case 1:
      set_status_led_enabled(!status_led_enabled_);
      break;
    case 2:
      set_rotated(!rotated_);
      break;
    case 3:
      close_settings_();
      identity_initialize("button", "", "");
      break;
    case 4:
      close_settings_();
      break;
  }
}

void DomovoiRuntime::close_settings_() {
  settings_open_ = false;
  settings_selection_ = 0;
  reset_home_screen_(millis());
}

void DomovoiRuntime::reset_home_screen_(uint32_t now_ms) { home_screen_epoch_ms_ = now_ms; }

void DomovoiRuntime::cycle_display_language_() {
  switch (display_language_) {
    case DisplayLanguage::EN:
      set_display_language("PL");
      break;
    case DisplayLanguage::PL:
      set_display_language("RU");
      break;
    case DisplayLanguage::RU:
      set_display_language("EN");
      break;
  }
}

void DomovoiRuntime::execute_plan_(const std::string &request_id, const TransactionPlan &plan,
                                   uint16_t maximum_read_bytes) {
  last_transaction_ = {};
  last_transaction_.present = true;
  last_transaction_.request_id = request_id;
  if (!valid_request_id(request_id) || plan.result != PlanResult::OK || hub_ == nullptr) {
    last_transaction_.outcome = IOHomeControlComponent::RemoteModemSessionOutcome::INVALID_PLAN;
    log_transaction_(last_transaction_);
    return;
  }
  const auto result = hub_->remote_modem_session(plan.bytes.data(), plan.bytes.size());
  if (mode_ == RuntimeMode::LAB && lab_fixed_frequency_) {
    hub_->set_radio_test_mode(true);
    hub_->get_radio()->change_frequency(lab_frequency_hz_);
    hub_->get_radio()->set_mode_rx();
  }
  last_transaction_.outcome = result.outcome;
  if (result.outcome != IOHomeControlComponent::RemoteModemSessionOutcome::COMPLETED)
    transaction_error_until_ms_ = millis() + TRANSACTION_ERROR_VISIBLE_MS;
  last_transaction_.completed_steps = result.completed_steps;
  last_transaction_.failed_step = result.failed_step;
  if (result.data_len <= last_transaction_.data.size() &&
      (maximum_read_bytes == 0 || result.data_len <= maximum_read_bytes)) {
    last_transaction_.data_len = result.data_len;
    std::copy(result.data, result.data + result.data_len, last_transaction_.data.begin());
  } else {
    last_transaction_.outcome = IOHomeControlComponent::RemoteModemSessionOutcome::INVALID_PLAN;
  }
  log_transaction_(last_transaction_);
}

void DomovoiRuntime::transaction_read(const std::string &request_id, uint16_t offset, uint16_t max_bytes) {
  execute_plan_(request_id, build_read_plan(identity_, offset, max_bytes), max_bytes);
}

void DomovoiRuntime::transaction_write(const std::string &request_id, uint16_t offset,
                                       const std::string &value_hex) {
  std::vector<uint8_t> value;
  if (!parse_hex_(value_hex, value, MAX_TRANSACTION_VALUE)) {
    execute_plan_(request_id, {PlanResult::INVALID_LENGTH, {}});
    return;
  }
  execute_plan_(request_id, build_write_plan(identity_, offset, value));
}

void DomovoiRuntime::transaction_empty_write(const std::string &request_id, uint16_t offset,
                                             uint16_t declared_length) {
  execute_plan_(request_id, build_empty_write_plan(identity_, offset, declared_length));
}

void DomovoiRuntime::log_transaction_(const LastTransaction &transaction) const {
  const char *outcome = IOHomeControlComponent::remote_modem_session_outcome_name(transaction.outcome);
  ESP_LOGI(TAG, "request=%s TRANSACTION result=%s completed=%u failed_step=%u data_len=%u",
           transaction.request_id.c_str(), outcome, transaction.completed_steps, transaction.failed_step,
           transaction.data_len);
  constexpr size_t CHUNK = 96;
  for (size_t offset = 0; offset < transaction.data_len; offset += CHUNK) {
    const size_t count = std::min(CHUNK, static_cast<size_t>(transaction.data_len) - offset);
    char text[(CHUNK * 2) + 1]{};
    for (size_t index = 0; index < count; ++index)
      std::snprintf(text + (index * 2), sizeof(text) - (index * 2), "%02X", transaction.data[offset + index]);
    ESP_LOGI(TAG, "request=%s TRANSACTION_DATA offset=%u total=%u data=%s", transaction.request_id.c_str(),
             static_cast<unsigned>(offset), transaction.data_len, text);
  }
}

void DomovoiRuntime::transaction_status(const std::string &request_id) const {
  if (!last_transaction_.present || last_transaction_.request_id != request_id) {
    ESP_LOGI(TAG, "request=%s TRANSACTION result=unknown", request_id.c_str());
    return;
  }
  log_transaction_(last_transaction_);
}

void DomovoiRuntime::lab_begin_unlock() {
  if (!lab_key_valid_) {
    ESP_LOGE(TAG, "lab unlock unavailable");
    return;
  }
#ifdef ESP_PLATFORM
  for (uint8_t &value : lab_nonce_)
    value = static_cast<uint8_t>(esp_random());
#else
  for (size_t index = 0; index < lab_nonce_.size(); ++index)
    lab_nonce_[index] = static_cast<uint8_t>(index + 1);
#endif
  lab_nonce_active_ = true;
  lab_nonce_created_ms_ = millis();
  char nonce_hex[33]{};
  for (size_t index = 0; index < lab_nonce_.size(); ++index)
    std::snprintf(nonce_hex + (index * 2), sizeof(nonce_hex) - (index * 2), "%02X", lab_nonce_[index]);
  ESP_LOGI(TAG, "lab challenge=%s", nonce_hex);
}

bool DomovoiRuntime::lab_complete_unlock(const std::string &proof_hex) {
  std::vector<uint8_t> proof;
  if (!lab_key_valid_ || !lab_nonce_active_ || millis() - lab_nonce_created_ms_ >= LAB_NONCE_LIFETIME_MS ||
      !parse_hex_(proof_hex, proof, 32) || proof.size() != 32) {
    lab_nonce_active_ = false;
    ESP_LOGW(TAG, "lab unlock rejected");
    return false;
  }
  lab_nonce_active_ = false;
  std::array<uint8_t, 32> expected{};
#ifdef ESP_PLATFORM
  std::array<uint8_t, 16 + 19> transcript{};
  std::copy(lab_nonce_.begin(), lab_nonce_.end(), transcript.begin());
  std::copy(LAB_TRANSCRIPT, LAB_TRANSCRIPT + std::strlen(LAB_TRANSCRIPT), transcript.begin() + lab_nonce_.size());
  std::array<uint8_t, 64> inner_key{};
  std::array<uint8_t, 64> outer_key{};
  for (size_t index = 0; index < inner_key.size(); ++index) {
    const uint8_t key_byte = index < lab_key_.size() ? lab_key_[index] : 0;
    inner_key[index] = key_byte ^ 0x36;
    outer_key[index] = key_byte ^ 0x5C;
  }
  std::array<uint8_t, crypto_hash_sha256_BYTES> inner_hash{};
  crypto_hash_sha256_state hash_state;
  const bool crypto_failed = crypto_hash_sha256_init(&hash_state) != 0 ||
                             crypto_hash_sha256_update(&hash_state, inner_key.data(), inner_key.size()) != 0 ||
                             crypto_hash_sha256_update(&hash_state, transcript.data(), transcript.size()) != 0 ||
                             crypto_hash_sha256_final(&hash_state, inner_hash.data()) != 0 ||
                             crypto_hash_sha256_init(&hash_state) != 0 ||
                             crypto_hash_sha256_update(&hash_state, outer_key.data(), outer_key.size()) != 0 ||
                             crypto_hash_sha256_update(&hash_state, inner_hash.data(), inner_hash.size()) != 0 ||
                             crypto_hash_sha256_final(&hash_state, expected.data()) != 0;
  if (crypto_failed) {
    ESP_LOGE(TAG, "lab unlock crypto failure");
    return false;
  }
#else
  (void) LAB_TRANSCRIPT;
  return false;
#endif
  uint8_t difference = 0;
  for (size_t index = 0; index < expected.size(); ++index)
    difference |= expected[index] ^ proof[index];
  if (difference != 0) {
    ESP_LOGW(TAG, "lab unlock rejected");
    return false;
  }
  mode_ = RuntimeMode::LAB;
  ESP_LOGI(TAG, "mode=LAB until reboot");
  return true;
}

void DomovoiRuntime::lab_session(const std::string &request_id, const std::string &plan_hex) {
  if (!lab_unlocked()) {
    ESP_LOGW(TAG, "request=%s LAB_SESSION result=mode_denied", request_id.c_str());
    return;
  }
  std::vector<uint8_t> plan;
  if (!parse_hex_(plan_hex, plan, 512)) {
    ESP_LOGE(TAG, "request=%s LAB_SESSION result=invalid_plan", request_id.c_str());
    return;
  }
  execute_plan_(request_id, {PlanResult::OK, std::move(plan)});
}

void DomovoiRuntime::lab_tx(const std::string &request_id, int32_t frequency, int32_t preamble,
                            const std::string &frame_hex) {
  if (!lab_unlocked()) {
    ESP_LOGW(TAG, "request=%s LAB_TX result=mode_denied", request_id.c_str());
    return;
  }
  std::vector<uint8_t> frame;
  if (!valid_request_id(request_id) || !parse_hex_(frame_hex, frame, FRAME_MAX_WIRE_SIZE) || hub_ == nullptr ||
      frequency < 0 || preamble < 0) {
    ESP_LOGE(TAG, "request=%s LAB_TX result=invalid_arguments", request_id.c_str());
    return;
  }
  if (hub_->remote_radio_busy()) {
    ESP_LOGW(TAG, "request=%s LAB_TX result=busy", request_id.c_str());
    return;
  }
  const TxResult result = hub_->remote_modem_send(frame.data(), frame.size(), static_cast<uint32_t>(frequency),
                                                  static_cast<uint16_t>(preamble));
  ESP_LOGI(TAG, "request=%s LAB_TX result=%s", request_id.c_str(), result.sent() ? "sent" : "failed");
}

void DomovoiRuntime::lab_listen_fixed(int32_t frequency) {
  if (!lab_unlocked() || hub_ == nullptr || hub_->remote_radio_busy() ||
      (frequency != static_cast<int32_t>(FREQ_CH1) && frequency != static_cast<int32_t>(FREQ_CH2) &&
       frequency != static_cast<int32_t>(FREQ_CH3))) {
    ESP_LOGW(TAG, "LAB_RX_FIXED result=rejected");
    return;
  }
  lab_frequency_hz_ = static_cast<uint32_t>(frequency);
  lab_fixed_frequency_ = true;
  hub_->set_radio_test_mode(true);
  hub_->get_radio()->change_frequency(lab_frequency_hz_);
  hub_->get_radio()->set_mode_rx();
  ESP_LOGI(TAG, "LAB_RX mode=fixed freq=%u", static_cast<unsigned>(lab_frequency_hz_));
}

void DomovoiRuntime::lab_listen_scan() {
  if (!lab_unlocked() || hub_ == nullptr || hub_->remote_radio_busy()) {
    ESP_LOGW(TAG, "LAB_RX_SCAN result=rejected");
    return;
  }
  lab_fixed_frequency_ = false;
  hub_->set_radio_test_mode(false);
  hub_->get_radio()->set_mode_rx();
  ESP_LOGI(TAG, "LAB_RX mode=scan channels=3");
}

void DomovoiRuntime::drain_lab_fixed() {
  if (lab_unlocked() && lab_fixed_frequency_ && hub_ != nullptr)
    hub_->drain_remote_modem_packet();
}

void DomovoiRuntime::log_device_status() const {
  const std::string a59 = identity_.valid() ? node_id_text_(identity_.a59_node_id) : "------";
  const std::string pump = identity_.valid() ? node_id_text_(identity_.pump_node_id) : "------";
  ESP_LOGI(TAG, "DEVICE_STATUS mode=%s identity=%s a59=%s pump=%s language=%s status_led=%s radio_ready=%s radio_busy=%s rotated=%s",
           mode_name(), identity_state_name(), a59.c_str(), pump.c_str(), display_language_name(),
           status_led_enabled_ ? "on" : "off", radio_ready() ? "true" : "false", radio_busy() ? "true" : "false",
           rotated_ ? "on" : "off");
}

}  // namespace esphome::home_io_control::alfea
