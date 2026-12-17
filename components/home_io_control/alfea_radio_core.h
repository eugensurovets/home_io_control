#pragma once

/// @file alfea_radio_core.h
/// @brief Pure, bounded Atlantic Alféa transaction plans and passive identity discovery.

#include "proto_frame.h"
#include "proto_timing.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace esphome::home_io_control::alfea {

inline constexpr uint16_t WRITE_OBJECT = 0x1001;
inline constexpr uint16_t READ_OBJECT = 0x1002;
inline constexpr uint32_t RADIO_FREQUENCY = FREQ_CH2;
inline constexpr uint16_t START_PREAMBLE = 48;
inline constexpr uint16_t RESPONSE_TIMEOUT_MS = 250;
inline constexpr size_t MAX_TRANSACTION_VALUE = 180;

struct InstallationIdentity {
  std::array<uint8_t, NODE_ID_SIZE> a59_node_id{};
  std::array<uint8_t, NODE_ID_SIZE> pump_node_id{};

  [[nodiscard]] bool valid() const;
  [[nodiscard]] bool operator==(const InstallationIdentity &) const = default;
};

enum class PlanResult : uint8_t {
  OK,
  INVALID_IDENTITY,
  INVALID_OFFSET,
  INVALID_LENGTH,
  TOO_LARGE,
};

struct TransactionPlan {
  PlanResult result{PlanResult::INVALID_LENGTH};
  std::vector<uint8_t> bytes;
};

/// Build the existing, proven Atlantic prepare/open/block/close read session.
TransactionPlan build_read_plan(const InstallationIdentity &identity, uint16_t offset, uint16_t max_bytes);

/// Build one write transfer. `value` may not be empty and is never automatically replayed.
TransactionPlan build_write_plan(const InstallationIdentity &identity, uint16_t offset,
                                 std::span<const uint8_t> value);

/// Build A59's deliberately empty write: open with a declared length and close without a data block.
TransactionPlan build_empty_write_plan(const InstallationIdentity &identity, uint16_t offset,
                                       uint16_t declared_length);

enum class DiscoveryOutcome : uint8_t {
  IGNORED,
  PROGRESSED,
  CANDIDATE_READY,
  RESET_MISMATCH,
};

/// Passive recognizer for the complete A59 heating-derogation sequence.
///
/// It sends nothing and only produces a candidate after three ordered transfers and matching reverse
/// acknowledgements. A mismatch resets the partial candidate instead of guessing either role.
class DerogationIdentityDiscovery {
 public:
  void start(uint32_t now_ms, uint32_t window_ms = 30000);
  void cancel();
  void tick(uint32_t now_ms);
  [[nodiscard]] DiscoveryOutcome observe(const IoFrame &frame, uint32_t now_ms);

  [[nodiscard]] bool active() const { return active_; }
  [[nodiscard]] bool candidate_ready() const { return candidate_ready_; }
  [[nodiscard]] uint32_t remaining_ms(uint32_t now_ms) const;
  [[nodiscard]] const InstallationIdentity &candidate() const { return candidate_; }

 private:
  enum class Stage : uint8_t {
    TARGET_OPEN,
    TARGET_OPEN_ACK,
    TARGET_DATA,
    TARGET_DATA_ACK,
    TARGET_CLOSE,
    TARGET_CLOSE_ACK,
    DURATION_OPEN,
    DURATION_OPEN_ACK,
    DURATION_CLOSE,
    DURATION_CLOSE_ACK,
    ENABLE_OPEN,
    ENABLE_OPEN_ACK,
    ENABLE_DATA,
    ENABLE_DATA_ACK,
    ENABLE_CLOSE,
    ENABLE_CLOSE_ACK,
    COMPLETE,
  };

  bool active_{false};
  bool candidate_ready_{false};
  uint32_t started_ms_{0};
  uint32_t window_ms_{30000};
  Stage stage_{Stage::TARGET_OPEN};
  InstallationIdentity candidate_{};
  uint8_t handle_{0};

  void reset_progress_();
  [[nodiscard]] bool expired_(uint32_t now_ms) const;
  [[nodiscard]] bool request_direction_(const IoFrame &frame) const;
  [[nodiscard]] bool response_direction_(const IoFrame &frame) const;
};

/// A separate radio-session owner. It never queues a second request.
class SessionOwner {
 public:
  [[nodiscard]] bool try_acquire();
  void release();
  [[nodiscard]] bool busy() const { return busy_; }

 private:
  bool busy_{false};
};

const char *plan_result_name(PlanResult result);

}  // namespace esphome::home_io_control::alfea
