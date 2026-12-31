#pragma once

#include "esphome/components/remote_base/remote_base.h"
#include "esphome/core/component.h"
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace esphome::s06_ir {

struct IrCode {
  std::string name;
  std::string group;
  uint32_t freq{38000};
  std::vector<int32_t> timings;
};

struct DaikinState {
  uint8_t power{0};  // 0 = OFF, 1 = ON (tracked locally)
  uint8_t mode{0};   // 0 = Cool (0x2), 1 = Dry (0x1), 2 = Fan (0x4), 3 = Heat (0x8)
  uint8_t fan{0};    // 0 = Auto (0x1), 1 = Low (0x8), 2 = Med (0x4), 3 = High (0x2)
  uint8_t temp{23};  // 16..30 °C
  uint8_t swing{0};  // 0/1
  uint8_t turbo{0};  // 0/1 (sends r1 high nibble = 0x3)
  uint8_t quiet{0};  // 0/1 (sends r1 high nibble = 0x9)
  uint8_t sleep{0};  // 0/1
};
static_assert(std::is_trivially_copyable<DaikinState>::value, "DaikinState must be trivially copyable");

struct DaikinTimerState {
  uint8_t on_en{0};    // 0/1
  uint8_t on_h{0};     // 0..23
  uint8_t on_m30{0};   // 0/1 (:30)
  uint8_t off_en{0};   // 0/1
  uint8_t off_h{22};   // 0..23
  uint8_t off_m30{1};  // 0/1 (:30)
};
static_assert(std::is_trivially_copyable<DaikinTimerState>::value, "DaikinTimerState must be trivially copyable");

class S06IRComponent : public Component, public remote_base::RemoteReceiverListener {
 public:
  void setup() override;
  void loop() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }
  void dump_config() override;

  bool on_receive(remote_base::RemoteReceiveData data) override;

  void set_receiver(remote_base::RemoteReceiverBase *receiver) { this->receiver_ = receiver; }
  void set_transmitter(remote_base::RemoteTransmitterBase *transmitter) { this->transmitter_ = transmitter; }

  const std::vector<IrCode> &codes() const { return this->codes_; }
  bool capturing() const { return this->capturing_; }
  bool has_captured() const { return this->captured_; }
  const std::vector<int32_t> &candidate() const { return this->candidate_; }

  void start_capture();
  bool save_candidate(const std::string &name, const std::string &group, uint32_t freq);
  bool save_code(const IrCode &code);
  bool send_code(size_t index);
  bool send_code_repeat(size_t index, uint32_t repeats);
  bool update_code(size_t index, const std::string &name, const std::string &group, uint32_t freq);
  bool send_timings(const std::vector<int32_t> &timings, uint32_t freq);
  bool delete_code(size_t index);
  std::string export_json() const;
  size_t import_json(const std::string &json);
  void clear_candidate();

  // Daikin WRC-HPC / HPGS02 64-bit stateful controller
  const DaikinState &daikin_state() const { return this->daikin_; }
  std::string daikin_state_json() const;
  bool daikin_command(const std::string &cmd);
  void daikin_sync_clock(int hour, int minute);
  bool daikin_set(bool power, const std::string &mode, const std::string &fan, int temp, bool swing, bool turbo,
                  bool quiet, bool sleep);
  bool daikin_send(bool power_toggle);
  bool daikin_turn_on();
  bool daikin_turn_off();
  std::array<uint8_t, 8> daikin_encode_frame(bool power_toggle) const;
  bool fan_running() const { return this->fan_running_; }
  uint32_t fan_hz() const { return this->fan_hz_; }
  std::string events_json() const;
  void log_event(const std::string &msg);

 protected:
  void load_codes();
  bool library_load_();
  bool library_save_();
  size_t library_migrate_kvs_();
  void daikin_load_state_();
  void daikin_save_state_();

  remote_base::RemoteReceiverBase *receiver_{nullptr};
  remote_base::RemoteTransmitterBase *transmitter_{nullptr};
  std::vector<IrCode> codes_;
  std::vector<int32_t> candidate_;
  DaikinState daikin_;
  DaikinTimerState daikin_timer_;
  bool capturing_{false};
  bool captured_{false};
  uint32_t capture_deadline_{0};
  uint32_t last_frame_ms_{0};
  uint32_t lib_bank_offset_{0};
  uint32_t lib_seq_{0};
  bool lib_legacy_{false};
  uint8_t daikin_clock_h_{0};
  uint8_t daikin_clock_m_{0};
  uint32_t daikin_clock_ms_{0};
  uint32_t tach_window_ms_{0};
  uint32_t tach_last_count_{0};
  uint8_t tach_off_streak_{0};
  uint32_t fan_hz_{0};
  bool fan_running_{false};
  std::vector<std::string> events_;
};

}  // namespace esphome::s06_ir
