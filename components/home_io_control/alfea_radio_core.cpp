/// @file alfea_radio_core.cpp
/// @brief Pure Atlantic Alféa typed transaction plan builder and passive discovery.

#include "alfea_radio_core.h"

#include <algorithm>
#include <cstring>

namespace esphome::home_io_control::alfea {

namespace {

constexpr uint8_t PLAN_VERSION = 2;
constexpr uint8_t MAX_PLAN_STEPS = 12;
constexpr uint8_t MAX_REPEAT_ITERATIONS = 16;
constexpr uint8_t BLOCK_VALUE_BYTES = 18;

void append_u16(std::vector<uint8_t> &out, uint16_t value) {
  out.push_back(static_cast<uint8_t>(value >> 8));
  out.push_back(static_cast<uint8_t>(value));
}

void append_u32(std::vector<uint8_t> &out, uint32_t value) {
  out.push_back(static_cast<uint8_t>(value >> 24));
  out.push_back(static_cast<uint8_t>(value >> 16));
  out.push_back(static_cast<uint8_t>(value >> 8));
  out.push_back(static_cast<uint8_t>(value));
}

std::vector<uint8_t> transfer_open(const InstallationIdentity &identity, uint8_t command, uint16_t object,
                                   uint16_t offset, uint16_t length) {
  IoFrame frame{};
  init_frame(frame, true, true, false, false);
  set_dst(frame, identity.pump_node_id.data());
  set_src(frame, identity.a59_node_id.data());
  const uint8_t data[] = {0x00, 0x0C, 0x00, static_cast<uint8_t>(object >> 8), static_cast<uint8_t>(object),
                          static_cast<uint8_t>(offset >> 8), static_cast<uint8_t>(offset),
                          static_cast<uint8_t>(length >> 8), static_cast<uint8_t>(length)};
  if (!set_cmd(frame, command, data, sizeof(data)))
    return {};
  std::vector<uint8_t> result(FRAME_MAX_WIRE_SIZE);
  const uint8_t size = serialize(frame, result.data(), result.size());
  result.resize(size);
  return result;
}

std::vector<uint8_t> transfer_block(const InstallationIdentity &identity, uint8_t handle, uint16_t chunk,
                                    std::span<const uint8_t> value = {}) {
  IoFrame frame{};
  init_frame(frame, true, false, true, false);
  set_dst(frame, identity.pump_node_id.data());
  set_src(frame, identity.a59_node_id.data());
  uint8_t data[3 + BLOCK_VALUE_BYTES] = {handle, static_cast<uint8_t>(chunk >> 8), static_cast<uint8_t>(chunk)};
  if (value.size() > BLOCK_VALUE_BYTES)
    return {};
  std::copy(value.begin(), value.end(), data + 3);
  if (!set_cmd(frame, 0x4A, data, static_cast<uint8_t>(3 + value.size())))
    return {};
  std::vector<uint8_t> result(FRAME_MAX_WIRE_SIZE);
  const uint8_t size = serialize(frame, result.data(), result.size());
  result.resize(size);
  return result;
}

struct Match {
  uint8_t offset;
  uint8_t kind;
  uint8_t operand;
};

struct Capture {
  uint8_t slot;
  uint8_t offset;
};

struct Patch {
  uint8_t offset;
  uint8_t slot;
};

struct Repeat {
  bool enabled{false};
  uint8_t length_hi_slot{0};
  uint8_t length_lo_slot{0};
  uint8_t divisor{0};
  uint8_t counter_tx_offset{0};
  uint8_t counter_response_offset{0};
  uint8_t collect_response_offset{0};
  uint8_t max_iterations{0};
};

struct Step {
  uint16_t delay_ms{0};
  uint16_t preamble{START_PREAMBLE};
  uint16_t timeout_ms{RESPONSE_TIMEOUT_MS};
  std::vector<uint8_t> tx;
  uint8_t response_len{0};
  std::vector<Match> matches;
  std::vector<Capture> captures;
  std::vector<Patch> patches;
  Repeat repeat{};
};

std::vector<Match> response_address_matches(const InstallationIdentity &identity) {
  std::vector<Match> result;
  for (uint8_t index = 0; index < NODE_ID_SIZE; ++index)
    result.push_back({static_cast<uint8_t>(2 + index), 0, identity.a59_node_id[index]});
  for (uint8_t index = 0; index < NODE_ID_SIZE; ++index)
    result.push_back({static_cast<uint8_t>(5 + index), 0, identity.pump_node_id[index]});
  return result;
}

void literal(std::vector<Match> &matches, uint8_t offset, uint8_t value) { matches.push_back({offset, 0, value}); }
void slot(std::vector<Match> &matches, uint8_t offset, uint8_t value) { matches.push_back({offset, 1, value}); }

TransactionPlan encode(std::vector<Step> steps) {
  if (steps.empty() || steps.size() > MAX_PLAN_STEPS)
    return {PlanResult::TOO_LARGE, {}};
  std::vector<uint8_t> out{PLAN_VERSION};
  append_u32(out, RADIO_FREQUENCY);
  out.push_back(static_cast<uint8_t>(steps.size()));
  uint32_t maximum_duration_ms = 0;
  for (const Step &step : steps) {
    if (step.tx.size() < FRAME_MIN_SIZE || step.tx.size() > FRAME_MAX_WIRE_SIZE || step.matches.size() > 16 ||
        step.captures.size() > 8 || step.patches.size() > 8)
      return {PlanResult::TOO_LARGE, {}};
    append_u16(out, step.delay_ms);
    append_u16(out, step.preamble);
    append_u16(out, step.timeout_ms);
    out.push_back(static_cast<uint8_t>(step.tx.size()));
    out.insert(out.end(), step.tx.begin(), step.tx.end());
    out.push_back(step.response_len);
    out.push_back(static_cast<uint8_t>(step.matches.size()));
    for (const Match &match : step.matches)
      out.insert(out.end(), {match.offset, match.kind, match.operand});
    out.push_back(static_cast<uint8_t>(step.captures.size()));
    for (const Capture &capture : step.captures)
      out.insert(out.end(), {capture.slot, capture.offset});
    out.push_back(static_cast<uint8_t>(step.patches.size()));
    for (const Patch &patch : step.patches)
      out.insert(out.end(), {patch.offset, patch.slot});
    if (!step.repeat.enabled) {
      out.push_back(0);
      maximum_duration_ms += step.delay_ms + step.timeout_ms;
    } else {
      out.insert(out.end(), {1, step.repeat.length_hi_slot, step.repeat.length_lo_slot, step.repeat.divisor,
                             step.repeat.counter_tx_offset, step.repeat.counter_response_offset,
                             step.repeat.collect_response_offset, step.repeat.max_iterations});
      maximum_duration_ms += step.repeat.max_iterations * (step.delay_ms + step.timeout_ms);
    }
  }
  if (out.size() > 512 || maximum_duration_ms > 5000)
    return {PlanResult::TOO_LARGE, {}};
  return {PlanResult::OK, std::move(out)};
}

Step write_open_step(const InstallationIdentity &identity, uint16_t offset, uint16_t length) {
  Step step;
  step.tx = transfer_open(identity, 0x48, WRITE_OBJECT, offset, length);
  step.response_len = 13;
  step.matches = response_address_matches(identity);
  literal(step.matches, 8, 0x49);
  literal(step.matches, 10, 0);
  literal(step.matches, 11, static_cast<uint8_t>(length >> 8));
  literal(step.matches, 12, static_cast<uint8_t>(length));
  step.captures.push_back({0, 9});
  return step;
}

Step block_step(const InstallationIdentity &identity, uint16_t chunk, std::span<const uint8_t> value,
                uint16_t delay_ms = 100) {
  Step step;
  step.delay_ms = delay_ms;
  step.tx = transfer_block(identity, 0, chunk, value);
  step.response_len = 12;
  step.matches = response_address_matches(identity);
  literal(step.matches, 8, 0x4B);
  literal(step.matches, 10, static_cast<uint8_t>(chunk >> 8));
  literal(step.matches, 11, static_cast<uint8_t>(chunk));
  slot(step.matches, 9, 0);
  step.patches.push_back({9, 0});
  return step;
}

bool transfer_open_matches(const IoFrame &frame, uint16_t offset) {
  return frame.cmd == 0x48 && frame.data_len == 9 && frame.data[0] == 0x00 && frame.data[1] == 0x0C &&
         frame.data[2] == 0x00 && frame.data[3] == 0x10 && frame.data[4] == 0x01 &&
         frame.data[5] == static_cast<uint8_t>(offset >> 8) && frame.data[6] == static_cast<uint8_t>(offset) &&
         frame.data[7] == 0x00 && frame.data[8] == 0x02;
}

bool block_matches(const IoFrame &frame, uint8_t handle, uint16_t chunk, std::span<const uint8_t> value) {
  return frame.cmd == 0x4A && frame.data_len == 3 + value.size() && frame.data[0] == handle &&
         frame.data[1] == static_cast<uint8_t>(chunk >> 8) && frame.data[2] == static_cast<uint8_t>(chunk) &&
         std::equal(value.begin(), value.end(), frame.data + 3);
}

bool open_ack_matches(const IoFrame &frame, uint8_t &handle) {
  if (frame.cmd != 0x49 || frame.data_len != 4 || frame.data[1] != 0 || frame.data[2] != 0 || frame.data[3] != 2)
    return false;
  handle = frame.data[0];
  return true;
}

bool block_ack_matches(const IoFrame &frame, uint8_t handle, uint16_t chunk) {
  return frame.cmd == 0x4B && frame.data_len >= 3 && frame.data[0] == handle &&
         frame.data[1] == static_cast<uint8_t>(chunk >> 8) && frame.data[2] == static_cast<uint8_t>(chunk);
}

bool same_node(const uint8_t actual[NODE_ID_SIZE], const std::array<uint8_t, NODE_ID_SIZE> &expected) {
  return std::equal(expected.begin(), expected.end(), actual);
}

}  // namespace

bool InstallationIdentity::valid() const {
  const bool a59_zero = std::all_of(a59_node_id.begin(), a59_node_id.end(), [](uint8_t value) { return value == 0; });
  const bool pump_zero =
      std::all_of(pump_node_id.begin(), pump_node_id.end(), [](uint8_t value) { return value == 0; });
  return !a59_zero && !pump_zero && a59_node_id != pump_node_id;
}

TransactionPlan build_read_plan(const InstallationIdentity &identity, uint16_t offset, uint16_t max_bytes) {
  if (!identity.valid())
    return {PlanResult::INVALID_IDENTITY, {}};
  if (offset == 0)
    return {PlanResult::INVALID_OFFSET, {}};
  if (max_bytes == 0 || max_bytes > 256)
    return {PlanResult::INVALID_LENGTH, {}};

  Step prepare;
  prepare.tx = transfer_open(identity, 0x46, WRITE_OBJECT, offset, 0);
  prepare.response_len = 13;
  prepare.matches = response_address_matches(identity);
  literal(prepare.matches, 8, 0x47);
  literal(prepare.matches, 11, 0);
  literal(prepare.matches, 12, 0);

  Step open;
  open.delay_ms = 100;
  open.tx = transfer_open(identity, 0x46, READ_OBJECT, offset, 0);
  open.response_len = 13;
  open.matches = response_address_matches(identity);
  literal(open.matches, 8, 0x47);
  literal(open.matches, 10, 1);
  open.captures = {{0, 9}, {1, 11}, {2, 12}};

  Step blocks;
  blocks.tx = transfer_block(identity, 0, 1);
  blocks.matches = response_address_matches(identity);
  literal(blocks.matches, 8, 0x4B);
  slot(blocks.matches, 9, 0);
  blocks.patches.push_back({9, 0});
  blocks.repeat = {.enabled = true,
                   .length_hi_slot = 1,
                   .length_lo_slot = 2,
                   .divisor = BLOCK_VALUE_BYTES,
                   .counter_tx_offset = 10,
                   .counter_response_offset = 10,
                   .collect_response_offset = 12,
                   .max_iterations = static_cast<uint8_t>(std::min<uint16_t>(
                       MAX_REPEAT_ITERATIONS, (max_bytes + BLOCK_VALUE_BYTES - 1) / BLOCK_VALUE_BYTES))};

  Step close = block_step(identity, 0, {});
  return encode({std::move(prepare), std::move(open), std::move(blocks), std::move(close)});
}

TransactionPlan build_write_plan(const InstallationIdentity &identity, uint16_t offset,
                                 std::span<const uint8_t> value) {
  if (!identity.valid())
    return {PlanResult::INVALID_IDENTITY, {}};
  if (offset == 0)
    return {PlanResult::INVALID_OFFSET, {}};
  if (value.empty())
    return {PlanResult::INVALID_LENGTH, {}};
  if (value.size() > MAX_TRANSACTION_VALUE)
    return {PlanResult::TOO_LARGE, {}};
  std::vector<Step> steps;
  steps.push_back(write_open_step(identity, offset, value.size()));
  const size_t chunks = (value.size() + BLOCK_VALUE_BYTES - 1) / BLOCK_VALUE_BYTES;
  for (size_t index = 0; index < chunks; ++index) {
    const size_t begin = index * BLOCK_VALUE_BYTES;
    const size_t count = std::min(static_cast<size_t>(BLOCK_VALUE_BYTES), value.size() - begin);
    const uint16_t counter = static_cast<uint16_t>(chunks - index);
    steps.push_back(block_step(identity, counter, value.subspan(begin, count)));
  }
  steps.push_back(block_step(identity, 0, {}));
  return encode(std::move(steps));
}

TransactionPlan build_empty_write_plan(const InstallationIdentity &identity, uint16_t offset,
                                       uint16_t declared_length) {
  if (!identity.valid())
    return {PlanResult::INVALID_IDENTITY, {}};
  if (offset == 0)
    return {PlanResult::INVALID_OFFSET, {}};
  if (declared_length == 0)
    return {PlanResult::INVALID_LENGTH, {}};
  return encode({write_open_step(identity, offset, declared_length), block_step(identity, 0, {})});
}

void DerogationIdentityDiscovery::start(uint32_t now_ms, uint32_t window_ms) {
  active_ = true;
  candidate_ready_ = false;
  started_ms_ = now_ms;
  window_ms_ = window_ms;
  reset_progress_();
}

void DerogationIdentityDiscovery::cancel() {
  active_ = false;
  candidate_ready_ = false;
  reset_progress_();
}

void DerogationIdentityDiscovery::tick(uint32_t now_ms) {
  if (active_ && expired_(now_ms))
    cancel();
}

uint32_t DerogationIdentityDiscovery::remaining_ms(uint32_t now_ms) const {
  if (!active_ || now_ms - started_ms_ >= window_ms_)
    return 0;
  return window_ms_ - (now_ms - started_ms_);
}

bool DerogationIdentityDiscovery::expired_(uint32_t now_ms) const { return now_ms - started_ms_ >= window_ms_; }

void DerogationIdentityDiscovery::reset_progress_() {
  stage_ = Stage::TARGET_OPEN;
  candidate_ = {};
  handle_ = 0;
}

bool DerogationIdentityDiscovery::request_direction_(const IoFrame &frame) const {
  return same_node(frame.src, candidate_.a59_node_id) && same_node(frame.dst, candidate_.pump_node_id);
}

bool DerogationIdentityDiscovery::response_direction_(const IoFrame &frame) const {
  return same_node(frame.src, candidate_.pump_node_id) && same_node(frame.dst, candidate_.a59_node_id);
}

DiscoveryOutcome DerogationIdentityDiscovery::observe(const IoFrame &frame, uint32_t now_ms) {
  if (!active_ || candidate_ready_)
    return DiscoveryOutcome::IGNORED;
  if (expired_(now_ms)) {
    cancel();
    return DiscoveryOutcome::RESET_MISMATCH;
  }

  if (stage_ == Stage::TARGET_OPEN) {
    if (!transfer_open_matches(frame, 0x010A))
      return DiscoveryOutcome::IGNORED;
    std::copy(frame.src, frame.src + NODE_ID_SIZE, candidate_.a59_node_id.begin());
    std::copy(frame.dst, frame.dst + NODE_ID_SIZE, candidate_.pump_node_id.begin());
    if (!candidate_.valid()) {
      reset_progress_();
      return DiscoveryOutcome::RESET_MISMATCH;
    }
    stage_ = Stage::TARGET_OPEN_ACK;
    return DiscoveryOutcome::PROGRESSED;
  }

  auto mismatch = [&]() {
    reset_progress_();
    return DiscoveryOutcome::RESET_MISMATCH;
  };
  if (!request_direction_(frame) && !response_direction_(frame))
    return DiscoveryOutcome::IGNORED;

  switch (stage_) {
    case Stage::TARGET_OPEN_ACK:
      if (!response_direction_(frame) || !open_ack_matches(frame, handle_)) return mismatch();
      stage_ = Stage::TARGET_DATA;
      break;
    case Stage::TARGET_DATA:
      if (!request_direction_(frame) || frame.cmd != 0x4A || frame.data_len != 5 || frame.data[0] != handle_ ||
          frame.data[1] != 0 || frame.data[2] != 1)
        return mismatch();
      stage_ = Stage::TARGET_DATA_ACK;
      break;
    case Stage::TARGET_DATA_ACK:
      if (!response_direction_(frame) || !block_ack_matches(frame, handle_, 1)) return mismatch();
      stage_ = Stage::TARGET_CLOSE;
      break;
    case Stage::TARGET_CLOSE:
      if (!request_direction_(frame) || !block_matches(frame, handle_, 0, {})) return mismatch();
      stage_ = Stage::TARGET_CLOSE_ACK;
      break;
    case Stage::TARGET_CLOSE_ACK:
      if (!response_direction_(frame) || !block_ack_matches(frame, handle_, 0)) return mismatch();
      stage_ = Stage::DURATION_OPEN;
      break;
    case Stage::DURATION_OPEN:
      if (!request_direction_(frame) || !transfer_open_matches(frame, 0x011B)) return mismatch();
      stage_ = Stage::DURATION_OPEN_ACK;
      break;
    case Stage::DURATION_OPEN_ACK:
      if (!response_direction_(frame) || !open_ack_matches(frame, handle_)) return mismatch();
      stage_ = Stage::DURATION_CLOSE;
      break;
    case Stage::DURATION_CLOSE:
      if (!request_direction_(frame) || !block_matches(frame, handle_, 0, {})) return mismatch();
      stage_ = Stage::DURATION_CLOSE_ACK;
      break;
    case Stage::DURATION_CLOSE_ACK:
      if (!response_direction_(frame) || !block_ack_matches(frame, handle_, 0)) return mismatch();
      stage_ = Stage::ENABLE_OPEN;
      break;
    case Stage::ENABLE_OPEN:
      if (!request_direction_(frame) || !transfer_open_matches(frame, 0x02DD)) return mismatch();
      stage_ = Stage::ENABLE_OPEN_ACK;
      break;
    case Stage::ENABLE_OPEN_ACK:
      if (!response_direction_(frame) || !open_ack_matches(frame, handle_)) return mismatch();
      stage_ = Stage::ENABLE_DATA;
      break;
    case Stage::ENABLE_DATA: {
      constexpr std::array<uint8_t, 2> ENABLE_VALUE{0x00, 0x01};
      if (!request_direction_(frame) || !block_matches(frame, handle_, 1, ENABLE_VALUE)) return mismatch();
      stage_ = Stage::ENABLE_DATA_ACK;
      break;
    }
    case Stage::ENABLE_DATA_ACK:
      if (!response_direction_(frame) || !block_ack_matches(frame, handle_, 1)) return mismatch();
      stage_ = Stage::ENABLE_CLOSE;
      break;
    case Stage::ENABLE_CLOSE:
      if (!request_direction_(frame) || !block_matches(frame, handle_, 0, {})) return mismatch();
      stage_ = Stage::ENABLE_CLOSE_ACK;
      break;
    case Stage::ENABLE_CLOSE_ACK:
      if (!response_direction_(frame) || !block_ack_matches(frame, handle_, 0)) return mismatch();
      stage_ = Stage::COMPLETE;
      candidate_ready_ = true;
      return DiscoveryOutcome::CANDIDATE_READY;
    case Stage::TARGET_OPEN:
    case Stage::COMPLETE:
      return DiscoveryOutcome::IGNORED;
  }
  return DiscoveryOutcome::PROGRESSED;
}

bool SessionOwner::try_acquire() {
  if (busy_)
    return false;
  busy_ = true;
  return true;
}

void SessionOwner::release() { busy_ = false; }

const char *plan_result_name(PlanResult result) {
  switch (result) {
    case PlanResult::OK:
      return "ok";
    case PlanResult::INVALID_IDENTITY:
      return "invalid_identity";
    case PlanResult::INVALID_OFFSET:
      return "invalid_offset";
    case PlanResult::INVALID_LENGTH:
      return "invalid_length";
    case PlanResult::TOO_LARGE:
      return "too_large";
  }
  return "unknown";
}

}  // namespace esphome::home_io_control::alfea
