// Domestia DMI wall-button bus for ESPHome (board v0.2/v0.3 with WT32-ETH01). User manual: ../../../manual/README.md.
//
// Receive:  IO35 (LM393, high = bus low) gives the edges. The edge ISR counts sync (≥ 4 ms high) and slots
//           (350–600 µs high). For each slot a hardware timer schedules ADC readings of the bus current (IO39, INA169):
//           2× in the answer window (+200/+260 µs after the falling edge) and 2× as reference (+440/+500 µs).
//           Difference > threshold (8 mA) = a module (button with code = slot) answers.
// Transmit: in slot k the timer drives IO4 high at +150 µs and low at +310 µs (current source ±30 mA), in N frames
//           starting at a frame with a long sync (start of the cycle). Only codes that once came from a real wall
//           button, only with "transmit allowed", at most 1 press per 2 s. The AC coupling on the board switches the
//           current source off after ±10 ms in any case.
// Lights:   RS485 module bus (38 400 8N1, receive only), light frame (type 2) = bitmap of the outputs. Which bit
//           belongs to which output is learned by the gateway itself from the button presses (learning mode).
#pragma once

#include "esphome/core/component.h"
#include "esphome/core/automation.h"
#include "esphome/core/preferences.h"
#include "esphome/components/uart/uart.h"
#include "esphome/components/switch/switch.h"
#include "esphome/components/button/button.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/text_sensor/text_sensor.h"

#include <driver/gptimer.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_adc/adc_cali.h>
#include <freertos/FreeRTOS.h>
#include <string>
#include <vector>

namespace esphome::dmi {

static const int MAX_OUTPUT = 64;      // switches "Output N" (code N−1)
static const int MAX_CODE = 128;       // slots per frame
static const uint16_t NO_BIT = 0xFFFF; // no bit learned
static const int RS_MAX = 80;          // values per RS485 frame
static const int RING = 32;      // frames between ISR and loop (±2.6 s)
// A module keeps answering for 4 frames after the last frame in which the button was pressed
// (measured: 46 of 50 short taps gave 5 frames = 1 pressed + 4 trailing).
static const int TRAIL_FRAMES = 4;
static const int TX_FRAMES = 5;   // short transmission: full cycle (3 frames) + 2, like a tap from a module

// One DMI frame, filled in by the ISR and handed to loop() through the ring.
struct Frame {
  uint32_t idx;
  uint32_t t_us;       // time of the sync (µs, low 32 bits)
  uint64_t hits[2];    // slots with answer current, bit s & 63 of hits[s >> 6] (including our own transmission)
  uint8_t nslots;
  bool long_sync;      // long sync (> 30 ms) = start of the cycle
  bool valid;          // no deviating pulse in the slot sequence
  int8_t tx_code;      // code we transmitted in this frame, -1 = none
  int16_t tx_delta;    // measured difference (raw) in our slot
  int16_t max_delta;   // largest difference (raw) in the other slots
  uint16_t ref_raw;    // reference current slot 0 (raw): idle current in the low phase
  uint16_t v_raw;      // bus voltage slot 0 in the low phase (raw, IO36)
  uint16_t t_v;        // slot 0: start of the voltage reading, µs after the falling edge (low phase lasts ±562 µs)
  uint16_t t_adc;      // slot 0: duration of the voltage reading (µs)
  uint16_t t_ref;      // slot 0: start of the last reference reading, µs after the falling edge
  uint16_t t_low;      // slot 0: duration of the low phase according to the comparator (µs)
  uint16_t vh_raw;     // bus voltage in the high phase after slot 0 (raw, IO36)
  uint8_t n_other;     // number of deviating pulses
};

class Dmi;

class DmiOutput : public switch_::Switch {
 public:
  void set_parent(Dmi *p) { this->parent_ = p; }
  void set_output(int o) { this->output_ = o; }
 protected:
  void write_state(bool state) override;
  Dmi *parent_{nullptr};
  int output_{0};
};

class DmiTransmit : public switch_::Switch {
 public:
  void set_parent(Dmi *p) { this->parent_ = p; }
 protected:
  void write_state(bool state) override;
  Dmi *parent_{nullptr};
};

class DmiLearning : public switch_::Switch {
 public:
  void set_parent(Dmi *p) { this->parent_ = p; }
 protected:
  void write_state(bool state) override;
  Dmi *parent_{nullptr};
};

class DmiClearLearning : public button::Button {
 public:
  void set_parent(Dmi *p) { this->parent_ = p; }
 protected:
  void press_action() override;
  Dmi *parent_{nullptr};
};

class DmiButton : public button::Button {
 public:
  void set_parent(Dmi *p) { this->parent_ = p; }
  void set_code(int c) { this->code_ = c; }
 protected:
  void press_action() override;
  Dmi *parent_{nullptr};
  int code_{0};
};

class Dmi : public Component, public uart::UARTDevice {
 public:
  Dmi() {
    for (auto &b : this->start_bit_) b = NO_BIT;
    for (auto &p : this->pending_) p.code = -1;
  }
  float get_setup_priority() const override { return setup_priority::HARDWARE; }  // before ethernet (IRAM ISR service)
  void setup() override;
  void loop() override;
  void dump_config() override;

  void set_pins(int edge, int transmit, int current, int voltage) {
    edge_pin_ = edge; transmit_pin_ = transmit; current_pin_ = current; voltage_pin_ = voltage;
  }
  void set_scale(float threshold_ma, float mv_per_ma, float divider) {
    threshold_ma_ = threshold_ma; mv_per_ma_ = mv_per_ma; divider_ = divider;
  }
  void add_output(DmiOutput *o, int output) { if (output >= 1 && output <= MAX_OUTPUT) outputs_[output - 1] = o; }
  void add_button(DmiButton *b, int code) { if (code >= 0 && code < MAX_CODE) buttons_[code] = b; }
  /// Start value for output N (from the YAML): bit in the light frame. Learning may overwrite it.
  void add_start_bit(int output, int type, int index, int bit) {
    if (output >= 1 && output <= MAX_OUTPUT) start_bit_[output - 1] = bit_id_(type, index, bit);
  }
  void add_known_code(int code) { if (code >= 0 && code < MAX_CODE) known_codes_[code >> 3] |= 1 << (code & 7); }
  void set_light_type(int t) { light_type_ = t; }
  void set_learning_switch(DmiLearning *s) { learning_sw_ = s; }
  void set_learning_status_sensor(text_sensor::TextSensor *s) { learning_status_s_ = s; }
  void set_learned_sensor(text_sensor::TextSensor *s) { learned_s_ = s; }
  void set_known_sensor(text_sensor::TextSensor *s) { known_s_ = s; }
  void set_transmit_switch(DmiTransmit *s) { transmit_sw_ = s; }
  void set_slots_sensor(sensor::Sensor *s) { slots_s_ = s; }
  void set_frame_duration_sensor(sensor::Sensor *s) { frame_duration_s_ = s; }
  void set_voltage_sensor(sensor::Sensor *s) { voltage_s_ = s; }
  void set_idle_current_sensor(sensor::Sensor *s) { idle_current_s_ = s; }
  void set_bus_active_sensor(binary_sensor::BinarySensor *s) { bus_active_s_ = s; }
  void set_rs485_active_sensor(binary_sensor::BinarySensor *s) { rs485_active_s_ = s; }
  void set_last_button_sensor(text_sensor::TextSensor *s) { last_button_s_ = s; }
  void set_last_transmission_sensor(text_sensor::TextSensor *s) { last_transmission_s_ = s; }
  void add_button_trigger(Trigger<int, std::string, int> *t) { button_triggers_.push_back(t); }

  /// Emulate a button. duration_ms ≤ 0 = short press (5 frames). Returns false (with a log line) if not allowed or possible.
  bool press(int code, int duration_ms);
  void set_transmit(bool allowed);
  bool transmit_allowed() const { return transmit_allowed_; }
  /// Light state from RS485 (output 1–64): -1 = unknown (not learned or no frame yet), 0 = off, 1 = on.
  int light_state(int output) const;
  void set_learning(bool on);
  void clear_learning_table();

  // ISRs (public for the C callbacks)
  static void edge_isr(void *arg);
  static bool alarm_isr(gptimer_handle_t t, const gptimer_alarm_event_data_t *e, void *arg);

 protected:
  // ---- ISR side (only used in ISRs, everything in DRAM: this object lives on the heap)
  enum : uint8_t { EV_TX_ON, EV_ANS, EV_TX_OFF, EV_V, EV_REF, EV_VH };
  struct Ev { uint64_t t; uint8_t kind; };
  void sync_(uint64_t now, uint32_t dur);
  void plan_slot_(uint64_t now, uint8_t s);
  void events_();
  void run_event_(uint8_t kind);
  void transmitter_off_();

  portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
  gptimer_handle_t timer_{nullptr};
  gptimer_alarm_config_t alarm_cfg_{};
  adc_oneshot_unit_handle_t adc_{nullptr};
  adc_channel_t ch_i_{}, ch_v_{};
  int threshold_raw_{540};
  uint64_t t_edge_{0};
  bool in_frame_{false};
  uint8_t slot_{0}, cur_slot_{0}, n_ref_{0};
  int32_t ans_sum_{0}, ref_sum_{0};
  Ev ev_[8];
  uint64_t slot_t0_{0};   // falling edge of the current slot
  uint8_t n_ev_{0}, ev_i_{0};
  Frame cur_{};
  uint32_t frame_idx_{0};
  Frame ring_[RING];
  volatile uint32_t ring_write_{0};
  uint32_t ring_read_{0};
  volatile uint32_t ring_full_{0};
  volatile int tx_req_code_{-1};
  volatile int tx_req_frames_{0};
  bool tx_active_{false};
  int tx_code_{-1}, tx_left_{0};

  // ---- loop side
  void process_frame_(const Frame &f);
  void report_(int code, const char *press, int duration_ms, int frames);
  void press_seen_(int code, uint32_t t0_ms);
  void learn_(int code, uint32_t t0_ms, uint32_t t1_ms);
  void learn_decide_(int code);
  void learning_status_(const char *fmt, ...);
  void save_table_();
  void publish_learning_state_();
  void publish_lights_();
  bool is_known_(int code) const;
  static uint16_t bit_id_(int type, int index, int bit) { return (uint16_t) (((type & 0x0F) << 10) | ((index & 0x7F) << 3) | (bit & 7)); }
  static void bit_text_(uint16_t id, char *buf, size_t n);
  void transmission_done_(bool ok, const char *reason);
  void rs485_byte_(uint8_t b);
  void rs485_frame_();
  float mv_(int raw) const;
  std::string name_(int code) const;         // name of the switch or button for this code, or ""
  std::string label_(int code) const;        // "14 (Reading lamp)" or "60"
  std::string output_text_(int code) const;  // "output 15 Reading lamp" or "output 15"

  int edge_pin_{35}, transmit_pin_{4}, current_pin_{39}, voltage_pin_{36};
  float threshold_ma_{8.0f}, mv_per_ma_{51.0f}, divider_{4.7f};
  adc_cali_handle_t cali_{nullptr};

  struct Press { bool active; uint32_t a, b; bool cycle, long_reported; uint32_t t_ms; };
  Press presses_[MAX_CODE]{};
  struct Hist { bool ok; uint32_t idx; uint64_t hits[2]; bool long_sync; };
  Hist h1_{}, h2_{};                // previous and the one before
  float fp_us_{82000.0f};           // average frame duration
  bool prev_ok_{false};
  uint32_t prev_idx_{0}, prev_t_{0};
  uint32_t last_frame_ms_{0};
  uint8_t last_slots_{0};
  uint32_t diag_ms_{0}, diag_n_{0}, diag_other_{0}, diag_incomplete_{0};
  uint64_t diag_v_{0}, diag_ref_{0};
  uint16_t diag_tv_{0}, diag_tadc_{0}, diag_tref_{0};   // largest values over 10 s
  uint16_t diag_tlow_min_{0xffff}, diag_tlow_max_{0};
  uint64_t diag_vh_{0};
  uint32_t diag_vh_n_{0};
  uint32_t ring_full_reported_{0};

  bool transmit_allowed_{false};
  bool tx_busy_{false};
  int tx_report_code_{-1}, tx_n_{0}, tx_frames_{0}, tx_seen_{0}, tx_delta_max_{0};
  uint32_t tx_start_ms_{0}, tx_end_ms_{0};

  uint8_t rs_buf_[RS_MAX + 2];
  uint8_t rs_n_{0};
  uint32_t rs_good_{0}, rs_bad_{0}, rs_last_ms_{0};
  int light_type_{2};
  uint8_t rs_light_[RS_MAX]{};      // values of the last light frame
  uint8_t rs_light_n_{0};
  uint32_t rs_light_ms_{0};
  int8_t light_published_[MAX_OUTPUT];   // last published state

  // ---- learning
  struct LearnTable {
    uint32_t version;
    uint16_t bit[MAX_CODE];          // code → bit in the light frame (NO_BIT = not learned)
    uint8_t seen[MAX_CODE / 8];      // codes that once came from a real wall button
  };
  struct Candidate { uint16_t bit; uint8_t n, on, off; };
  struct Stat { uint8_t obs, multi, n_cand; Candidate cand[4]; };
  struct Flip { uint32_t ms; uint16_t bit; uint8_t to; };
  struct Pending { int16_t code; uint32_t t0, t1; };
  LearnTable table_{};
  ESPPreferenceObject pref_;
  bool learning_{true};
  uint16_t start_bit_[MAX_OUTPUT];
  uint8_t known_codes_[MAX_CODE / 8]{};
  Stat stat_[MAX_CODE]{};
  Flip flips_[32]{};
  uint8_t flip_i_{0};
  Pending pending_[8]{};

  DmiOutput *outputs_[MAX_OUTPUT]{};
  DmiButton *buttons_[MAX_CODE]{};
  DmiLearning *learning_sw_{nullptr};
  DmiTransmit *transmit_sw_{nullptr};
  sensor::Sensor *slots_s_{nullptr}, *frame_duration_s_{nullptr}, *voltage_s_{nullptr}, *idle_current_s_{nullptr};
  binary_sensor::BinarySensor *bus_active_s_{nullptr}, *rs485_active_s_{nullptr};
  text_sensor::TextSensor *last_button_s_{nullptr}, *last_transmission_s_{nullptr};
  text_sensor::TextSensor *learning_status_s_{nullptr}, *learned_s_{nullptr}, *known_s_{nullptr};
  std::vector<Trigger<int, std::string, int> *> button_triggers_;
};

}  // namespace esphome::dmi
