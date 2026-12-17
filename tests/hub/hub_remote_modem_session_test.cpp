#include "hub_core.h"
#include "proto_frame.h"

#include "stubs/radio_test_common.h"
#include "support/hub_rig.h"

#include <gtest/gtest.h>

#include <cstring>
#include <deque>
#include <vector>

using namespace esphome::home_io_control;

namespace {

constexpr uint8_t MODEM_NODE[NODE_ID_SIZE] = {0xAC, 0xDC, 0x35};
constexpr uint8_t PUMP_NODE[NODE_ID_SIZE] = {0x77, 0x88, 0x99};
constexpr uint8_t TEST_KEY[AES_KEY_SIZE] = {0xDE, 0xCA, 0xFC, 0x0F, 0xFE, 0xE0, 0xFF, 0x1C,
                                            0xEB, 0xAD, 0xBE, 0xEF, 0xF0, 0x0D, 0xBA, 0x11};

class SessionRadio : public MockRadio {
 public:
  bool check_for_packet(RadioRxPacket &packet) override {
    check_count_++;
    if (packets_.empty())
      return false;
    packet = packets_.front();
    packets_.pop_front();
    return true;
  }

  void set_mode_rx() override { mode_rx_count_++; }

  void queue_session_packet(const std::vector<uint8_t> &bytes) {
    RadioRxPacket packet{};
    packet.len = static_cast<uint8_t>(bytes.size());
    packet.freq_hz = FREQ_CH2;
    std::memcpy(packet.data, bytes.data(), bytes.size());
    packets_.push_back(packet);
  }

  [[nodiscard]] int check_count() const { return check_count_; }
  [[nodiscard]] int mode_rx_count() const { return mode_rx_count_; }

 private:
  std::deque<RadioRxPacket> packets_;
  int check_count_{0};
  int mode_rx_count_{0};
};

std::vector<uint8_t> make_frame(const uint8_t src[NODE_ID_SIZE], const uint8_t dst[NODE_ID_SIZE], uint8_t command,
                                uint8_t value, bool start) {
  IoFrame frame{};
  init_frame(frame, /*is_2w=*/true, start, /*end=*/!start, /*low_power=*/false);
  set_src(frame, src);
  set_dst(frame, dst);
  EXPECT_TRUE(set_cmd(frame, command, &value, 1));
  uint8_t bytes[FRAME_MAX_WIRE_SIZE]{};
  const uint8_t length = serialize(frame, bytes, sizeof(bytes));
  EXPECT_GT(length, 0);
  return {bytes, bytes + length};
}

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

std::vector<uint8_t> one_step_plan(const std::vector<uint8_t> &tx, const std::vector<uint8_t> &reply,
                                   uint16_t timeout_ms = 10) {
  std::vector<uint8_t> plan{2};
  append_u32(plan, FREQ_CH2);
  plan.push_back(1);                    // step count
  append_u16(plan, 0);                 // delay
  append_u16(plan, 48);                // preamble bytes
  append_u16(plan, timeout_ms);         // reply timeout
  plan.push_back(tx.size());
  plan.insert(plan.end(), tx.begin(), tx.end());
  plan.push_back(reply.size());         // exact response length
  plan.push_back(1);                    // one literal matcher
  plan.insert(plan.end(), {8, 0, reply[8]});  // command byte
  plan.push_back(0);                    // captures
  plan.push_back(0);                    // patches
  plan.push_back(0);                    // no repeat
  return plan;
}

struct SessionFixture {
  test::TestableHub hub;
  SessionRadio radio;
  std::vector<uint8_t> request{make_frame(MODEM_NODE, PUMP_NODE, 0x46, 0x10, true)};
  std::vector<uint8_t> response{make_frame(PUMP_NODE, MODEM_NODE, 0x47, 0x20, false)};

  SessionFixture() { test::start_hub(hub, radio, MODEM_NODE, TEST_KEY); }
};

}  // namespace

TEST(HubRemoteModemSession, CompletesOneBoundedExchangeAndRestoresPassiveRx) {
  SessionFixture fixture;
  fixture.radio.queue_session_packet(fixture.response);
  const std::vector<uint8_t> plan = one_step_plan(fixture.request, fixture.response);

  const auto result = fixture.hub.remote_modem_session(plan.data(), plan.size());

  EXPECT_EQ(result.outcome, test::TestableHub::RemoteModemSessionOutcome::COMPLETED);
  EXPECT_EQ(result.completed_steps, 1);
  EXPECT_EQ(result.failed_step, 1);
  EXPECT_EQ(fixture.radio.get_send_count(), 1);
  EXPECT_EQ(fixture.radio.get_sent_data().at(0), fixture.request);
  ASSERT_EQ(fixture.radio.get_tx_configs().size(), 1u);
  EXPECT_EQ(fixture.radio.get_tx_configs().front().freq_hz, FREQ_CH2);
  EXPECT_EQ(fixture.radio.get_tx_configs().front().preamble_len, 48);
  EXPECT_EQ(fixture.radio.mode_rx_count(), 2) << "session entry and every exit restore RX";
  EXPECT_FALSE(fixture.hub.busy_);
}

TEST(HubRemoteModemSession, IgnoresUnrelatedFrameBeforeMatchingReply) {
  SessionFixture fixture;
  const std::vector<uint8_t> unrelated = make_frame(PUMP_NODE, MODEM_NODE, 0x48, 0x99, false);
  fixture.radio.queue_session_packet(unrelated);
  fixture.radio.queue_session_packet(fixture.response);
  const std::vector<uint8_t> plan = one_step_plan(fixture.request, fixture.response);

  const auto result = fixture.hub.remote_modem_session(plan.data(), plan.size());

  EXPECT_EQ(result.outcome, test::TestableHub::RemoteModemSessionOutcome::COMPLETED);
  EXPECT_EQ(fixture.radio.check_count(), 2);
  EXPECT_EQ(fixture.radio.get_send_count(), 1);
  EXPECT_EQ(fixture.radio.mode_rx_count(), 2);
}

TEST(HubRemoteModemSession, TimeoutSendsOnceAndRestoresPassiveRx) {
  SessionFixture fixture;
  const std::vector<uint8_t> plan = one_step_plan(fixture.request, fixture.response);

  const auto result = fixture.hub.remote_modem_session(plan.data(), plan.size());

  EXPECT_EQ(result.outcome, test::TestableHub::RemoteModemSessionOutcome::STEP_TIMEOUT);
  EXPECT_EQ(result.completed_steps, 0);
  EXPECT_EQ(result.failed_step, 0);
  EXPECT_EQ(fixture.radio.get_send_count(), 1) << "a timed-out write-like frame is never replayed";
  EXPECT_EQ(fixture.radio.mode_rx_count(), 2);
  EXPECT_FALSE(fixture.hub.busy_);
}

TEST(HubRemoteModemSession, RadioFailureSendsOnceAndRestoresPassiveRx) {
  SessionFixture fixture;
  fixture.radio.queue_tx_result(false);
  const std::vector<uint8_t> plan = one_step_plan(fixture.request, fixture.response);

  const auto result = fixture.hub.remote_modem_session(plan.data(), plan.size());

  EXPECT_EQ(result.outcome, test::TestableHub::RemoteModemSessionOutcome::RADIO_FAILURE);
  EXPECT_EQ(fixture.radio.get_send_count(), 1);
  EXPECT_EQ(fixture.radio.mode_rx_count(), 2);
  EXPECT_FALSE(fixture.hub.busy_);
}

TEST(HubRemoteModemSession, InvalidPlanTouchesNeitherTxNorRadioMode) {
  SessionFixture fixture;
  std::vector<uint8_t> plan = one_step_plan(fixture.request, fixture.response);
  plan[0] = 1;  // only binary plan v2 is accepted

  const auto result = fixture.hub.remote_modem_session(plan.data(), plan.size());

  EXPECT_EQ(result.outcome, test::TestableHub::RemoteModemSessionOutcome::INVALID_PLAN);
  EXPECT_EQ(fixture.radio.get_send_count(), 0);
  EXPECT_EQ(fixture.radio.mode_rx_count(), 0);
  EXPECT_FALSE(fixture.hub.busy_);
}
