#include "alfea_radio_core.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <span>
#include <vector>

using namespace esphome::home_io_control;
using namespace esphome::home_io_control::alfea;

namespace {

constexpr std::array<uint8_t, 3> A59{0x11, 0x22, 0x33};
constexpr std::array<uint8_t, 3> PUMP{0x44, 0x55, 0x66};

IoFrame make_frame(const std::array<uint8_t, 3> &source, const std::array<uint8_t, 3> &destination,
                   uint8_t command, std::span<const uint8_t> data) {
  IoFrame frame{};
  init_frame(frame, true, true, false, false);
  set_src(frame, source.data());
  set_dst(frame, destination.data());
  assert(set_cmd(frame, command, data.data(), data.size()));
  return frame;
}

IoFrame open(uint16_t offset) {
  const std::array<uint8_t, 9> data{0x00, 0x0C, 0x00, 0x10, 0x01, static_cast<uint8_t>(offset >> 8),
                                    static_cast<uint8_t>(offset), 0x00, 0x02};
  return make_frame(A59, PUMP, 0x48, data);
}

IoFrame open_ack(uint8_t handle) {
  const std::array<uint8_t, 4> data{handle, 0x00, 0x00, 0x02};
  return make_frame(PUMP, A59, 0x49, data);
}

IoFrame block(uint8_t handle, uint16_t chunk, std::span<const uint8_t> value = {}) {
  std::vector<uint8_t> data{handle, static_cast<uint8_t>(chunk >> 8), static_cast<uint8_t>(chunk)};
  data.insert(data.end(), value.begin(), value.end());
  return make_frame(A59, PUMP, 0x4A, data);
}

IoFrame block_ack(uint8_t handle, uint16_t chunk) {
  const std::array<uint8_t, 3> data{handle, static_cast<uint8_t>(chunk >> 8), static_cast<uint8_t>(chunk)};
  return make_frame(PUMP, A59, 0x4B, data);
}

void observe(DerogationIdentityDiscovery &discovery, const IoFrame &frame, uint32_t &now) {
  const DiscoveryOutcome result = discovery.observe(frame, ++now);
  assert(result == DiscoveryOutcome::PROGRESSED || result == DiscoveryOutcome::CANDIDATE_READY);
}

void test_plans() {
  const InstallationIdentity identity{A59, PUMP};
  const std::array<uint8_t, 2> target{0x00, 0xE6};
  const TransactionPlan write = build_write_plan(identity, 0x0089, target);
  assert(write.result == PlanResult::OK);
  assert(write.bytes[0] == 2);
  assert(write.bytes[5] == 3);  // open, one data block, close

  const std::array<uint8_t, 18> expected_open{
      0x51, 0x00, 0x44, 0x55, 0x66, 0x11, 0x22, 0x33, 0x48,
      0x00, 0x0C, 0x00, 0x10, 0x01, 0x00, 0x89, 0x00, 0x02};
  assert(std::search(write.bytes.begin(), write.bytes.end(), expected_open.begin(), expected_open.end()) !=
         write.bytes.end());

  const TransactionPlan empty = build_empty_write_plan(identity, 0x011B, 2);
  assert(empty.result == PlanResult::OK);
  assert(empty.bytes[5] == 2);  // open and close only

  const TransactionPlan read = build_read_plan(identity, 0x00F1, 3);
  assert(read.result == PlanResult::OK);
  assert(read.bytes[5] == 4);  // prepare, open, repeated block, close

  assert(build_write_plan(identity, 0x0089, {}).result == PlanResult::INVALID_LENGTH);
  assert(build_read_plan(identity, 0x00F1, 0).result == PlanResult::INVALID_LENGTH);
}

void test_complete_derogation_fingerprint() {
  DerogationIdentityDiscovery discovery;
  uint32_t now = 100;
  discovery.start(now);
  constexpr uint8_t TARGET_HANDLE = 0x31;
  constexpr uint8_t DURATION_HANDLE = 0x32;
  constexpr uint8_t ENABLE_HANDLE = 0x33;
  const std::array<uint8_t, 2> target{0x00, 0xEB};
  const std::array<uint8_t, 2> enabled{0x00, 0x01};

  observe(discovery, open(0x010A), now);
  observe(discovery, open_ack(TARGET_HANDLE), now);
  observe(discovery, block(TARGET_HANDLE, 1, target), now);
  observe(discovery, block_ack(TARGET_HANDLE, 1), now);
  observe(discovery, block(TARGET_HANDLE, 0), now);
  observe(discovery, block_ack(TARGET_HANDLE, 0), now);
  observe(discovery, open(0x011B), now);
  observe(discovery, open_ack(DURATION_HANDLE), now);
  observe(discovery, block(DURATION_HANDLE, 0), now);
  observe(discovery, block_ack(DURATION_HANDLE, 0), now);
  observe(discovery, open(0x02DD), now);
  observe(discovery, open_ack(ENABLE_HANDLE), now);
  observe(discovery, block(ENABLE_HANDLE, 1, enabled), now);
  observe(discovery, block_ack(ENABLE_HANDLE, 1), now);
  observe(discovery, block(ENABLE_HANDLE, 0), now);
  observe(discovery, block_ack(ENABLE_HANDLE, 0), now);

  assert(discovery.candidate_ready());
  const InstallationIdentity expected{A59, PUMP};
  assert(discovery.candidate() == expected);
}

void test_incomplete_or_wrong_sequence_never_becomes_candidate() {
  DerogationIdentityDiscovery discovery;
  uint32_t now = 0;
  discovery.start(now);
  observe(discovery, open(0x010A), now);
  const IoFrame wrong = open_ack(0x22);
  observe(discovery, wrong, now);
  const std::array<uint8_t, 2> enabled{0x00, 0x01};
  assert(discovery.observe(block(0x23, 1, enabled), ++now) == DiscoveryOutcome::RESET_MISMATCH);
  assert(!discovery.candidate_ready());
  discovery.tick(30001);
  assert(!discovery.active());
}

void test_session_owner_rejects_second_caller() {
  SessionOwner owner;
  assert(owner.try_acquire());
  assert(!owner.try_acquire());
  owner.release();
  assert(owner.try_acquire());
  owner.release();
}

}  // namespace

int main() {
  test_plans();
  test_complete_derogation_fingerprint();
  test_incomplete_or_wrong_sequence_never_becomes_candidate();
  test_session_owner_rejects_second_caller();
  return 0;
}
