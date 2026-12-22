#include "dmi.h"
#include "esphome/core/log.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"

#include <driver/gpio.h>
#include <esp_adc/adc_cali_scheme.h>
#include <esp_private/adc_private.h>  // adc_oneshot_read_isr (ISR-safe, as in the IDF test app)
#include <soc/gpio_reg.h>
#include <soc/soc.h>
#include <cinttypes>
#include <cstdarg>
#include <cstring>
#include <cstdio>

namespace esphome::dmi {

static const char *const TAG = "dmi";

static inline bool IRAM_ATTR read_pin(int p) {
  return p < 32 ? (REG_READ(GPIO_IN_REG) >> p) & 1 : (REG_READ(GPIO_IN1_REG) >> (p - 32)) & 1;
}

// ===================================================================== ISR side

void IRAM_ATTR Dmi::transmitter_off_() { REG_WRITE(GPIO_OUT_W1TC_REG, 1UL << this->transmit_pin_); }

void IRAM_ATTR Dmi::edge_isr(void *arg) {
  Dmi *d = static_cast<Dmi *>(arg);
  uint64_t now = 0;
  gptimer_get_raw_count(d->timer_, &now);
  bool io35 = read_pin(d->edge_pin_);
  portENTER_CRITICAL_ISR(&d->mux_);
  uint32_t dur = (uint32_t) (now - d->t_edge_);
  d->t_edge_ = now;
  if (io35) {                      // IO35 rises = bus falls; dur = how long the bus was high
    d->transmitter_off_();         // safety: on every falling bus edge the transmitter is off
    if (dur >= 4000) {
      d->sync_(now, dur);
    } else if (dur >= 350 && dur <= 600) {
      if (d->in_frame_ && d->cur_.valid && d->slot_ < MAX_CODE) {
        uint8_t s = d->slot_++;
        d->cur_.nslots = d->slot_;
        d->plan_slot_(now, s);
      }
    } else if (d->in_frame_) {     // other pulse: the slot sequence is over (frame B, interference, ISR too late …)
      d->cur_.valid = false;
      if (d->cur_.n_other < 255) d->cur_.n_other++;
    }
  } else if (d->in_frame_ && d->slot_ == 1 && d->cur_.t_low == 0) {   // bus rises after slot 0
    d->cur_.t_low = (uint16_t) (now - d->slot_t0_);
  }
  portEXIT_CRITICAL_ISR(&d->mux_);
}

void IRAM_ATTR Dmi::sync_(uint64_t now, uint32_t dur) {
  // close the previous frame; frames without slots (frame B: addressing) do not count
  if (this->in_frame_ && this->cur_.nslots > 0) {
    this->cur_.idx = this->frame_idx_++;
    uint32_t w = this->ring_write_;
    if (w - this->ring_read_ < RING) {
      this->ring_[w % RING] = this->cur_;
      this->ring_write_ = w + 1;
    } else {
      this->ring_full_ = this->ring_full_ + 1;
    }
    if (this->tx_active_ && this->cur_.tx_code >= 0 && --this->tx_left_ <= 0) {   // transmit frames done
      this->tx_active_ = false;
      this->tx_code_ = -1;
    }
  }
  bool long_sync = dur > 30000;
  if (!this->tx_active_ && this->tx_req_code_ >= 0 && long_sync) {   // transmitting starts at the start of the cycle
    this->tx_active_ = true;
    this->tx_code_ = this->tx_req_code_;
    this->tx_left_ = this->tx_req_frames_;
    this->tx_req_code_ = -1;
  }
  Frame &c = this->cur_;
  c.t_us = (uint32_t) now;
  c.hits[0] = c.hits[1] = 0;
  c.nslots = 0;
  c.long_sync = long_sync;
  c.valid = true;
  c.tx_code = this->tx_active_ ? (int8_t) this->tx_code_ : (int8_t) -1;
  c.tx_delta = 0;
  c.max_delta = 0;
  c.ref_raw = 0;
  c.v_raw = 0;
  c.t_v = c.t_adc = c.t_ref = c.t_low = c.vh_raw = 0;
  c.n_other = 0;
  this->slot_ = 0;
  this->in_frame_ = true;
  this->n_ev_ = 0;
  this->ev_i_ = 0;
  gptimer_set_alarm_action(this->timer_, nullptr);
}

void IRAM_ATTR Dmi::plan_slot_(uint64_t now, uint8_t s) {
  bool tx = this->cur_.tx_code == (int8_t) s;
  uint8_t n = 0;
  if (tx) this->ev_[n++] = {now + 150, EV_TX_ON};
  this->ev_[n++] = {now + 200, EV_ANS};
  this->ev_[n++] = {now + 260, EV_ANS};
  if (tx) this->ev_[n++] = {now + 310, EV_TX_OFF};
  if (s == 0) this->ev_[n++] = {now + 380, EV_V};   // after the answer window, well before the end of the low phase
  this->ev_[n++] = {now + 440, EV_REF};
  this->ev_[n++] = {now + 500, EV_REF};
  if (s == 0) this->ev_[n++] = {now + 800, EV_VH};   // high phase of slot 1 (±562 to ±1049 µs)
  this->n_ev_ = n;
  this->ev_i_ = 0;
  this->cur_slot_ = s;
  this->slot_t0_ = now;
  this->ans_sum_ = 0;
  this->ref_sum_ = 0;
  this->n_ref_ = 0;
  this->events_();
}

// Runs the events that are due and sets the alarm to the next one. If that one is already past (ISR late,
// slow ADC reading), run it right away: whether the ESP32 timer still fires an alarm in the past is not certain.
void IRAM_ATTR Dmi::events_() {
  for (;;) {
    uint64_t now = 0;
    gptimer_get_raw_count(this->timer_, &now);
    while (this->ev_i_ < this->n_ev_ && this->ev_[this->ev_i_].t <= now + 5) {
      this->run_event_(this->ev_[this->ev_i_].kind);
      this->ev_i_++;
      gptimer_get_raw_count(this->timer_, &now);
    }
    if (this->ev_i_ >= this->n_ev_) {
      gptimer_set_alarm_action(this->timer_, nullptr);
      return;
    }
    this->alarm_cfg_.alarm_count = this->ev_[this->ev_i_].t;
    this->alarm_cfg_.reload_count = 0;
    this->alarm_cfg_.flags.auto_reload_on_alarm = 0;
    gptimer_set_alarm_action(this->timer_, &this->alarm_cfg_);
    gptimer_get_raw_count(this->timer_, &now);
    if (now + 2 < this->ev_[this->ev_i_].t) return;   // alarm is in the future
  }
}

void IRAM_ATTR Dmi::run_event_(uint8_t kind) {
  int raw = 0;
  uint8_t s = this->cur_slot_;
  switch (kind) {
    case EV_TX_ON:
      if (this->cur_.valid && this->cur_.tx_code == (int8_t) s && this->transmit_pin_ < 32)
        REG_WRITE(GPIO_OUT_W1TS_REG, 1UL << this->transmit_pin_);
      break;
    case EV_TX_OFF:
      this->transmitter_off_();
      break;
    case EV_ANS:
      adc_oneshot_read_isr(this->adc_, this->ch_i_, &raw);
      this->ans_sum_ += raw;
      break;
    case EV_V: {
      uint64_t t0 = 0, t1 = 0;
      gptimer_get_raw_count(this->timer_, &t0);
      adc_oneshot_read_isr(this->adc_, this->ch_v_, &raw);
      gptimer_get_raw_count(this->timer_, &t1);
      this->cur_.v_raw = (uint16_t) raw;
      this->cur_.t_v = (uint16_t) (t0 - this->slot_t0_);
      this->cur_.t_adc = (uint16_t) (t1 - t0);
      break;
    }
    case EV_VH:
      adc_oneshot_read_isr(this->adc_, this->ch_v_, &raw);
      this->cur_.vh_raw = (uint16_t) raw;
      break;
    case EV_REF:
      if (s == 0 && this->n_ref_ == 1) {
        uint64_t t = 0;
        gptimer_get_raw_count(this->timer_, &t);
        this->cur_.t_ref = (uint16_t) (t - this->slot_t0_);
      }
      adc_oneshot_read_isr(this->adc_, this->ch_i_, &raw);
      this->ref_sum_ += raw;
      if (++this->n_ref_ == 2) {
        int delta = (this->ans_sum_ - this->ref_sum_) / 2;
        if (delta > this->threshold_raw_) this->cur_.hits[s >> 6] |= (1ULL << (s & 63));
        if (this->cur_.tx_code == (int8_t) s) {
          this->cur_.tx_delta = (int16_t) delta;
        } else if (delta > this->cur_.max_delta) {
          this->cur_.max_delta = (int16_t) delta;
        }
        if (s == 0) this->cur_.ref_raw = (uint16_t) (this->ref_sum_ / 2);
      }
      break;
  }
}

bool IRAM_ATTR Dmi::alarm_isr(gptimer_handle_t t, const gptimer_alarm_event_data_t *e, void *arg) {
  Dmi *d = static_cast<Dmi *>(arg);
  portENTER_CRITICAL_ISR(&d->mux_);
  d->events_();
  portEXIT_CRITICAL_ISR(&d->mux_);
  return false;
}

// ===================================================================== setup

void Dmi::setup() {
  for (int i = 0; i < MAX_OUTPUT; i++) this->light_published_[i] = -1;

  // 0. learning table from flash; outputs without a learned bit get the start value from the YAML
  this->pref_ = global_preferences->make_preference<LearnTable>(fnv1_hash("dmi_learn_table"), true);
  if (!this->pref_.load(&this->table_) || this->table_.version != 1) {
    memset(&this->table_, 0, sizeof(this->table_));
    this->table_.version = 1;
    for (auto &b : this->table_.bit) b = NO_BIT;
  }
  for (int o = 0; o < MAX_OUTPUT; o++)
    if (this->table_.bit[o] == NO_BIT && this->start_bit_[o] != NO_BIT) this->table_.bit[o] = this->start_bit_[o];

  // 1. transmitter: low, first of all
  gpio_config_t o = {};
  o.pin_bit_mask = 1ULL << this->transmit_pin_;
  o.mode = GPIO_MODE_OUTPUT;
  gpio_config(&o);
  gpio_set_level((gpio_num_t) this->transmit_pin_, 0);

  // 2. ADC1: current (IO39) and voltage (IO36), 12 dB, 12 bit
  adc_unit_t unit;
  adc_oneshot_io_to_channel(this->current_pin_, &unit, &this->ch_i_);
  adc_oneshot_io_to_channel(this->voltage_pin_, &unit, &this->ch_v_);
  adc_oneshot_unit_init_cfg_t u = {};
  u.unit_id = ADC_UNIT_1;
  u.ulp_mode = ADC_ULP_MODE_DISABLE;
  if (adc_oneshot_new_unit(&u, &this->adc_) != ESP_OK) {
    ESP_LOGE(TAG, "ADC1 not available");
    this->mark_failed();
    return;
  }
  adc_oneshot_chan_cfg_t c = {};
  c.atten = ADC_ATTEN_DB_12;
  c.bitwidth = ADC_BITWIDTH_12;
  adc_oneshot_config_channel(this->adc_, this->ch_i_, &c);
  adc_oneshot_config_channel(this->adc_, this->ch_v_, &c);
  int raw;
  adc_oneshot_read(this->adc_, this->ch_i_, &raw);
  adc_oneshot_read(this->adc_, this->ch_v_, &raw);
  adc_cali_line_fitting_config_t k = {};
  k.unit_id = ADC_UNIT_1;
  k.atten = ADC_ATTEN_DB_12;
  k.bitwidth = ADC_BITWIDTH_12;
  if (adc_cali_create_scheme_line_fitting(&k, &this->cali_) != ESP_OK) this->cali_ = nullptr;
  float mv_per_raw = (this->mv_(3000) - this->mv_(1000)) / 2000.0f;
  if (mv_per_raw < 0.3f || mv_per_raw > 1.5f) mv_per_raw = 3100.0f / 4095.0f;
  this->threshold_raw_ = (int) (this->threshold_ma_ * this->mv_per_ma_ / mv_per_raw);

  // 3. hardware timer 1 MHz, ISR cache-safe (sdkconfig via __init__.py)
  gptimer_config_t tc = {};
  tc.clk_src = GPTIMER_CLK_SRC_DEFAULT;
  tc.direction = GPTIMER_COUNT_UP;
  tc.resolution_hz = 1000000;
  tc.intr_priority = 1;
  ESP_ERROR_CHECK(gptimer_new_timer(&tc, &this->timer_));
  gptimer_event_callbacks_t cbs = {};
  cbs.on_alarm = &Dmi::alarm_isr;
  ESP_ERROR_CHECK(gptimer_register_event_callbacks(this->timer_, &cbs, this));
  ESP_ERROR_CHECK(gptimer_enable(this->timer_));
  ESP_ERROR_CHECK(gptimer_start(this->timer_));

  // 4. edges on IO35 (pull-up on the board), interrupt service IRAM-safe, before ethernet installs it
  gpio_config_t i = {};
  i.pin_bit_mask = 1ULL << this->edge_pin_;
  i.mode = GPIO_MODE_INPUT;
  i.intr_type = GPIO_INTR_ANYEDGE;
  gpio_config(&i);
  esp_err_t err = gpio_install_isr_service(ESP_INTR_FLAG_IRAM | ESP_INTR_FLAG_LEVEL1);
  if (err == ESP_ERR_INVALID_STATE)
    ESP_LOGW(TAG, "GPIO interrupt service already existed (not IRAM-safe): edges may drop out briefly while writing flash");
  ESP_ERROR_CHECK(gpio_isr_handler_add((gpio_num_t) this->edge_pin_, &Dmi::edge_isr, this));

  // 5. learning mode (default on) and transmit (default off): restored state
  if (this->learning_sw_ != nullptr) {
    auto st = this->learning_sw_->get_initial_state_with_restore_mode();
    this->set_learning(!st.has_value() || *st);
  }
  this->publish_learning_state_();
  if (this->transmit_sw_ != nullptr) {
    auto st = this->transmit_sw_->get_initial_state_with_restore_mode();
    this->set_transmit(st.has_value() && *st);
  }
}

void Dmi::dump_config() {
  ESP_LOGCONFIG(TAG,
                "DMI button bus:\n"
                "  edge IO%d, transmit IO%d, current IO%d, voltage IO%d\n"
                "  threshold %.1f mA (%d raw), %.0f mV/mA, divider %.2f\n"
                "  transmit: %s",
                this->edge_pin_, this->transmit_pin_, this->current_pin_, this->voltage_pin_, this->threshold_ma_,
                this->threshold_raw_, this->mv_per_ma_, this->divider_, this->transmit_allowed_ ? "allowed" : "OFF");
  ESP_LOGCONFIG(TAG, "  learning mode: %s, light frame type %d", this->learning_ ? "on" : "off (table frozen)",
                this->light_type_);
  for (int c = 0; c < MAX_CODE; c++) {
    if (this->table_.bit[c] == NO_BIT) continue;
    char b[16];
    bit_text_(this->table_.bit[c], b, sizeof(b));
    ESP_LOGCONFIG(TAG, "  code %d → bit %s  %s%s", c, b, c < MAX_OUTPUT ? this->output_text_(c).c_str() : "",
                  c < MAX_OUTPUT && this->table_.bit[c] == this->start_bit_[c] ? " (YAML)" : "");
  }
}

float Dmi::mv_(int raw) const {
  int mv = 0;
  if (this->cali_ != nullptr && adc_cali_raw_to_voltage(this->cali_, raw, &mv) == ESP_OK) return (float) mv;
  return raw * 3100.0f / 4095.0f;
}

std::string Dmi::name_(int code) const {
  const EntityBase *e = nullptr;
  if (code >= 0 && code < MAX_OUTPUT && this->outputs_[code] != nullptr) e = this->outputs_[code];
  else if (code >= 0 && code < MAX_CODE && this->buttons_[code] != nullptr) e = this->buttons_[code];
  if (e == nullptr) return "";
  char buf[64];
  size_t n = e->write_name_to(buf, sizeof(buf));
  return std::string(buf, n);
}

std::string Dmi::label_(int code) const {
  std::string n = this->name_(code);
  return n.empty() ? std::to_string(code) : std::to_string(code) + " (" + n + ")";
}

std::string Dmi::output_text_(int code) const {
  std::string n = this->name_(code);
  std::string o = "output " + std::to_string(code + 1);
  if (n.empty() || n == "Output " + std::to_string(code + 1)) return o;   // do not repeat the default name
  return o + " " + n;
}

// ===================================================================== loop side

void Dmi::loop() {
  // 1. frames from the ISR
  while (this->ring_read_ != this->ring_write_) {
    Frame f = this->ring_[this->ring_read_ % RING];
    this->ring_read_++;
    this->process_frame_(f);
  }
  if (this->ring_full_ != this->ring_full_reported_) {
    ESP_LOGW(TAG, "%" PRIu32 " frames lost (loop too slow)", this->ring_full_ - this->ring_full_reported_);
    this->ring_full_reported_ = this->ring_full_;
  }

  // 2. RS485
  uint8_t b;
  while (this->available() && this->read_byte(&b)) this->rs485_byte_(b);

  uint32_t now = millis();

  // 2b. learning: observations whose window has passed
  for (auto &p : this->pending_) {
    if (p.code < 0 || (int32_t) (now - p.t1) < 0) continue;
    int code = p.code;
    p.code = -1;
    this->learn_(code, p.t0, p.t1);
  }

  // 3. follow up on the transmission
  if (this->tx_busy_) {
    if (this->tx_frames_ >= this->tx_n_) {
      this->transmission_done_(this->tx_seen_ * 2 >= this->tx_n_, nullptr);
    } else if (now - this->tx_start_ms_ > 1500 + (uint32_t) this->tx_n_ * 120) {
      portENTER_CRITICAL(&this->mux_);
      this->tx_req_code_ = -1;
      portEXIT_CRITICAL(&this->mux_);
      this->transmission_done_(false, "no start of cycle seen");
    }
  }

  // 4. diagnostics every 10 s
  if (now - this->diag_ms_ >= 10000) {
    this->diag_ms_ = now;
    bool bus = now - this->last_frame_ms_ < 1000;
    bool rs = now - this->rs_last_ms_ < 2000;
    if (this->bus_active_s_ != nullptr) this->bus_active_s_->publish_state(bus);
    if (this->rs485_active_s_ != nullptr) this->rs485_active_s_->publish_state(rs);
    if (bus && this->diag_n_ > 0) {
      if (this->slots_s_ != nullptr) this->slots_s_->publish_state(this->last_slots_);
      if (this->frame_duration_s_ != nullptr) this->frame_duration_s_->publish_state(this->fp_us_ / 1000.0f);
      if (this->voltage_s_ != nullptr)
        this->voltage_s_->publish_state(this->mv_((int) (this->diag_v_ / this->diag_n_)) * this->divider_ / 1000.0f);
      if (this->idle_current_s_ != nullptr)
        this->idle_current_s_->publish_state(this->mv_((int) (this->diag_ref_ / this->diag_n_)) / this->mv_per_ma_);
      float vh = this->diag_vh_n_ ? this->mv_((int) (this->diag_vh_ / this->diag_vh_n_)) * this->divider_ / 1000.0f : 0.0f;
      ESP_LOGD(TAG, "slot 0: low phase %u-%u µs, low voltage read at +%u µs (ADC %u µs), reference at +%u µs; "
               "bus voltage high %.2f V", this->diag_tlow_min_, this->diag_tlow_max_, this->diag_tv_, this->diag_tadc_,
               this->diag_tref_, vh);
    }
    if (this->diag_other_ || this->diag_incomplete_)
      ESP_LOGD(TAG, "10 s: %" PRIu32 " frames, %" PRIu32 " with deviating pulse, %" PRIu32 " incomplete", this->diag_n_,
               this->diag_other_, this->diag_incomplete_);
    if (!rs && this->rs_bad_ > 20)
      ESP_LOGW(TAG, "RS485: %" PRIu32 " bad frames, no good ones: swap A and B on J3?", this->rs_bad_);
    this->diag_n_ = this->diag_other_ = this->diag_incomplete_ = 0;
    this->diag_v_ = this->diag_ref_ = 0;
    this->diag_tv_ = this->diag_tadc_ = this->diag_tref_ = this->diag_tlow_max_ = 0;
    this->diag_tlow_min_ = 0xffff;
    this->diag_vh_ = 0;
    this->diag_vh_n_ = 0;
  }
}

void Dmi::process_frame_(const Frame &f) {
  this->last_frame_ms_ = millis();
  if (this->prev_ok_ && f.idx == this->prev_idx_ + 1) {
    uint32_t dt = f.t_us - this->prev_t_;
    if (dt > 40000 && dt < 200000) this->fp_us_ = this->fp_us_ * 0.98f + dt * 0.02f;
  }
  this->prev_ok_ = true;
  this->prev_idx_ = f.idx;
  this->prev_t_ = f.t_us;

  this->diag_n_++;
  if (f.n_other) this->diag_other_++;
  if (f.nslots < 50) this->diag_incomplete_++;
  else this->last_slots_ = f.nslots;
  this->diag_v_ += f.v_raw;
  this->diag_ref_ += f.ref_raw;
  if (f.t_v > this->diag_tv_) this->diag_tv_ = f.t_v;
  if (f.t_adc > this->diag_tadc_) this->diag_tadc_ = f.t_adc;
  if (f.t_ref > this->diag_tref_) this->diag_tref_ = f.t_ref;
  if (f.t_low > 0) {
    if (f.t_low < this->diag_tlow_min_) this->diag_tlow_min_ = f.t_low;
    if (f.t_low > this->diag_tlow_max_) this->diag_tlow_max_ = f.t_low;
  }
  if (f.vh_raw > 0) {
    this->diag_vh_ += f.vh_raw;
    this->diag_vh_n_++;
  }

  // follow up on our own transmission
  uint64_t hits[2] = {f.hits[0], f.hits[1]};
  if (f.tx_code >= 0) {
    uint64_t bit = 1ULL << (f.tx_code & 63);
    uint64_t &h = hits[f.tx_code >> 6];
    this->tx_frames_++;
    if (h & bit) this->tx_seen_++;
    if (f.tx_delta > this->tx_delta_max_) this->tx_delta_max_ = f.tx_delta;
    h &= ~bit;                         // our own press is not a button press
  }

  // button presses: hits within 3 frames = one press; it only counts once it covers a full cycle
  // (frame with long sync + the next 2), like the master does
  for (int code = 0; code < MAX_CODE; code++) {
    int w = code >> 6;
    uint64_t bit = 1ULL << (code & 63);
    Press &d = this->presses_[code];
    if (hits[w] & bit) {
      if (!d.active) {
        d = {true, f.idx, f.idx, false, false, millis()};
      } else {
        d.b = f.idx;
      }
      if (this->h2_.ok && this->h2_.idx + 2 == f.idx && this->h1_.ok && this->h1_.idx + 1 == f.idx &&
          this->h2_.long_sync && (this->h2_.hits[w] & bit) && (this->h1_.hits[w] & bit))
        d.cycle = true;
    }
    if (!d.active) continue;
    int fp_ms = (int) (this->fp_us_ / 1000.0f);
    if (f.idx - d.b > 2) {             // released (and the trailing frames are over)
      int frames = (int) (d.b - d.a + 1);
      if (!d.cycle) {
        ESP_LOGD(TAG, "code %s: %d frames, no full cycle: not counted", this->label_(code).c_str(), frames);
      } else if (!d.long_reported) {
        int n = frames - TRAIL_FRAMES;   // frames in which the button was pressed
        if (n < 1) n = 1;
        int duration = n * fp_ms;
        this->report_(code, duration >= 2000 ? "long" : "short", duration, frames);
        this->press_seen_(code, d.t_ms);
      }
      d.active = false;
    } else if (d.cycle && !d.long_reported) {
      int duration = ((int) (f.idx - d.a + 1) - TRAIL_FRAMES) * fp_ms;   // pressed at least this long
      if (duration >= 2000) {
        this->report_(code, "long", duration, (int) (f.idx - d.a + 1));
        this->press_seen_(code, d.t_ms);
        d.long_reported = true;
      }
    }
  }
  this->h2_ = this->h1_;
  this->h1_ = {true, f.idx, {hits[0], hits[1]}, f.long_sync};
}

void Dmi::report_(int code, const char *press, int duration_ms, int frames) {
  ESP_LOGI(TAG, "button: code %s %s, %d ms (%d frames)", this->label_(code).c_str(), press, duration_ms, frames);
  if (this->last_button_s_ != nullptr) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%s %s %d ms", this->label_(code).c_str(), press, duration_ms);
    this->last_button_s_->publish_state(buf);
  }
  std::string s(press);
  for (auto *t : this->button_triggers_) t->trigger(code, s, duration_ms);
}

// ===================================================================== transmit

void Dmi::set_transmit(bool allowed) {
  this->transmit_allowed_ = allowed;
  if (!allowed) {                    // also stop a running transmission right away
    portENTER_CRITICAL(&this->mux_);
    this->tx_req_code_ = -1;
    this->tx_active_ = false;
    this->tx_code_ = -1;
    this->cur_.tx_code = -1;
    this->transmitter_off_();
    portEXIT_CRITICAL(&this->mux_);
  }
  if (this->transmit_sw_ != nullptr) this->transmit_sw_->publish_state(allowed);
  ESP_LOGI(TAG, "transmit %s", allowed ? "allowed" : "off");
}

bool Dmi::press(int code, int duration_ms) {
  if (!this->transmit_allowed_) {
    ESP_LOGW(TAG, "press code %d refused: transmit is off", code);
    return false;
  }
  if (!this->is_known_(code)) {
    ESP_LOGW(TAG, "press code %d refused: never seen from a wall button (or outside 0–%d)", code, MAX_CODE - 1);
    return false;
  }
  uint32_t now = millis();
  if (now - this->last_frame_ms_ > 500) {
    ESP_LOGW(TAG, "press code %d refused: no bus traffic", code);
    return false;
  }
  if (this->tx_busy_ || (this->tx_end_ms_ != 0 && now - this->tx_end_ms_ < 2000)) {
    ESP_LOGW(TAG, "press code %d refused: previous press less than 2 s ago", code);
    return false;
  }
  int frames = TX_FRAMES;   // short press: full cycle + 2
  if (duration_ms > 0) {
    if (duration_ms > 10000) duration_ms = 10000;
    frames = (int) ((float) duration_ms * 1000.0f / this->fp_us_) + TX_FRAMES;
  }
  this->tx_busy_ = true;
  this->tx_start_ms_ = now;
  this->tx_report_code_ = code;
  this->tx_n_ = frames;
  this->tx_frames_ = this->tx_seen_ = this->tx_delta_max_ = 0;
  portENTER_CRITICAL(&this->mux_);
  this->tx_req_frames_ = frames;
  this->tx_req_code_ = code;
  portEXIT_CRITICAL(&this->mux_);
  ESP_LOGI(TAG, "press code %s, %d frames", this->label_(code).c_str(), frames);
  return true;
}

void Dmi::transmission_done_(bool ok, const char *reason) {
  int fp_ms = (int) (this->fp_us_ / 1000.0f);
  float ma = this->mv_(2048 + this->tx_delta_max_) - this->mv_(2048);
  ma /= this->mv_per_ma_;
  char buf[96];
  if (reason != nullptr) {
    snprintf(buf, sizeof(buf), "code %d: failed (%s)", this->tx_report_code_, reason);
    ESP_LOGW(TAG, "transmission %s", buf);
  } else {
    snprintf(buf, sizeof(buf), "code %d: %d/%d frames seen, %.0f mA%s", this->tx_report_code_, this->tx_seen_,
             this->tx_n_, ma, ok ? "" : " (too few!)");
    if (ok) ESP_LOGI(TAG, "transmission %s, ±%d ms", buf, this->tx_n_ * fp_ms);
    else ESP_LOGW(TAG, "transmission %s", buf);
  }
  if (this->last_transmission_s_ != nullptr) this->last_transmission_s_->publish_state(buf);
  this->tx_busy_ = false;
  this->tx_end_ms_ = millis();
  if (this->tx_end_ms_ == 0) this->tx_end_ms_ = 1;
}

// ===================================================================== RS485 (lights)
// Frame: [type < 0x80] [0x80|value …] [0x80|(Σ values & 0x7f)] [0x7f]

void Dmi::rs485_byte_(uint8_t b) {
  if (b == 0x7F) {
    if (this->rs_n_ >= 2) this->rs485_frame_();
    this->rs_n_ = 0;
    return;
  }
  if (b < 0x80) {                    // type byte: new frame
    this->rs_buf_[0] = b;
    this->rs_n_ = 1;
    return;
  }
  if (this->rs_n_ == 0) return;
  if (this->rs_n_ < sizeof(this->rs_buf_)) {
    this->rs_buf_[this->rs_n_++] = b;
  } else {
    this->rs_n_ = 0;
    this->rs_bad_++;
  }
}

void Dmi::rs485_frame_() {
  uint8_t type = this->rs_buf_[0];
  int nv = this->rs_n_ - 2;          // values without type and checksum
  uint32_t sum = 0;
  for (int i = 0; i < nv; i++) sum += this->rs_buf_[1 + i] & 0x7F;
  if ((sum & 0x7F) != (this->rs_buf_[this->rs_n_ - 1] & 0x7F)) {
    this->rs_bad_++;
    return;
  }
  this->rs_good_++;
  this->rs_last_ms_ = millis();
  if (type != this->light_type_ || nv <= 0 || nv > RS_MAX) return;   // light frame = state of the outputs
  uint32_t now = millis();
  bool compare = this->rs_light_n_ == nv;
  for (int i = 0; i < nv; i++) {
    uint8_t v = this->rs_buf_[1 + i] & 0x7F;
    uint8_t x = compare ? (uint8_t) (v ^ this->rs_light_[i]) : 0;
    for (int b = 0; x != 0 && b < 7; b++) {
      if (!((x >> b) & 1)) continue;
      Flip &fl = this->flips_[this->flip_i_++ % 32];
      fl = {now, bit_id_(type, i, b), (uint8_t) ((v >> b) & 1)};
    }
    this->rs_light_[i] = v;
  }
  this->rs_light_n_ = nv;
  this->rs_light_ms_ = now;
  this->publish_lights_();
}

int Dmi::light_state(int output) const {
  if (output < 1 || output > MAX_OUTPUT || this->rs_light_n_ == 0) return -1;
  uint16_t id = this->table_.bit[output - 1];
  if (id == NO_BIT || (id >> 10) != this->light_type_) return -1;
  int idx = (id >> 3) & 0x7F, bit = id & 7;
  if (idx >= this->rs_light_n_) return -1;
  return (this->rs_light_[idx] >> bit) & 1;
}

void Dmi::publish_lights_() {
  bool by_us = this->tx_report_code_ >= 0 && millis() - this->tx_start_ms_ < 3000;
  for (int o = 0; o < MAX_OUTPUT; o++) {
    int on = this->light_state(o + 1);
    if (on < 0 || on == this->light_published_[o]) continue;
    bool first = this->light_published_[o] < 0;
    this->light_published_[o] = (int8_t) on;
    if (!first)
      ESP_LOGI(TAG, "%s %s%s", this->output_text_(o).c_str(), on ? "on" : "off",
               by_us && this->tx_report_code_ == o ? " (after our press)" : "");
    if (this->outputs_[o] != nullptr) this->outputs_[o]->publish_state(on);
  }
}

// ===================================================================== learning
// After every counted press of code k: which bits of the light frame toggled between 0.3 s before the press and
// ±1.5 s after it? Code k ↔ bit b if b toggled on (almost) every press, went on at least once and off at least once,
// and no other bit does so.

bool Dmi::is_known_(int code) const {
  if (code < 0 || code >= MAX_CODE) return false;
  int i = code >> 3, m = 1 << (code & 7);
  return (this->table_.seen[i] & m) || (this->known_codes_[i] & m);
}

void Dmi::press_seen_(int code, uint32_t t0_ms) {
  if (code < 0 || code >= MAX_CODE) return;
  int i = code >> 3, m = 1 << (code & 7);
  if (!(this->table_.seen[i] & m)) {
    this->table_.seen[i] |= m;
    this->save_table_();
    this->publish_learning_state_();
    ESP_LOGI(TAG, "new wall button: code %s", this->label_(code).c_str());
  }
  if (!this->learning_) return;
  uint32_t now = millis();
  if (this->tx_busy_ || (this->tx_end_ms_ != 0 && now - this->tx_end_ms_ < 3000)) return;   // our own transmission
  uint32_t t1 = t0_ms + 1500;
  if ((int32_t) (now - t1) > 0) t1 = now;
  Pending *free_slot = nullptr;
  for (auto &p : this->pending_) {
    if (p.code == code) return;                             // already being handled
    if (p.code < 0 && free_slot == nullptr) free_slot = &p;
  }
  if (free_slot == nullptr) free_slot = &this->pending_[0];   // full (8 at once): the first one is dropped
  *free_slot = {(int16_t) code, t0_ms - 300, t1};
}

void Dmi::learn_(int code, uint32_t t0, uint32_t t1) {
  if (!this->learning_) return;
  if (this->rs_light_n_ == 0 || millis() - this->rs_light_ms_ > 2000) {
    this->learning_status_("code %s: no light frames on RS485, nothing learned", this->label_(code).c_str());
    return;
  }
  // toggles in the window; a bit that toggles twice (there and back) does not count
  uint16_t fb[8];
  uint8_t fn[8];
  int nf = 0;
  for (const auto &fl : this->flips_) {
    if (fl.ms == 0 || (int32_t) (fl.ms - t0) < 0 || (int32_t) (t1 - fl.ms) < 0) continue;
    int k = 0;
    while (k < nf && fb[k] != fl.bit) k++;
    if (k < nf) {
      fb[k] = fb[--nf];
      fn[k] = fn[nf];
    } else if (nf < 8) {
      fb[nf] = fl.bit;
      fn[nf++] = fl.to;
    }
  }
  if (nf == 0) {
    this->learning_status_("code %s: no light toggled (not counted)", this->label_(code).c_str());
    return;
  }
  Stat &st = this->stat_[code];
  if (st.obs < 255) st.obs++;
  if (nf >= 2 && st.multi < 255) st.multi++;
  for (int k = 0; k < nf; k++) {
    int c = 0;
    while (c < st.n_cand && st.cand[c].bit != fb[k]) c++;
    if (c == st.n_cand) {
      if (st.n_cand == 4) continue;
      st.cand[st.n_cand++] = {fb[k], 0, 0, 0};
    }
    Candidate &cd = st.cand[c];
    if (cd.n < 255) cd.n++;
    if (fn[k] && cd.on < 255) cd.on++;
    if (!fn[k] && cd.off < 255) cd.off++;
  }
  this->learn_decide_(code);
}

void Dmi::learn_decide_(int code) {
  Stat &st = this->stat_[code];
  char b[16];
  if (st.obs < 2) {
    bit_text_(st.cand[0].bit, b, sizeof(b));
    this->learning_status_("code %s: %d light(s) toggled (bit %s …), press again to confirm", this->label_(code).c_str(),
                           st.n_cand, b);
    return;
  }
  int n_ok = 0;
  uint16_t best = NO_BIT;
  for (int c = 0; c < st.n_cand; c++) {
    const Candidate &cd = st.cand[c];
    if (st.obs - cd.n <= st.obs / 5 && cd.on > 0 && cd.off > 0) {
      n_ok++;
      best = cd.bit;
    }
  }
  if (n_ok != 1) {
    if (n_ok == 0 && st.multi * 2 > st.obs)
      this->learning_status_("code %s: switches several lights (group or all off), no output", this->label_(code).c_str());
    else if (n_ok == 0)
      this->learning_status_("code %s: %d presses, no light yet that went both on and off", this->label_(code).c_str(),
                             st.obs);
    else
      this->learning_status_("code %s: still uncertain (%d candidate lights), press again", this->label_(code).c_str(), n_ok);
    return;
  }
  bit_text_(best, b, sizeof(b));
  if (this->table_.bit[code] == best) {
    this->learning_status_("%s (code %d) = bit %s: confirmed (%d presses)", this->output_text_(code).c_str(), code, b,
                           st.obs);
    return;
  }
  for (int c = 0; c < MAX_CODE; c++) {                 // a bit belongs to one code
    if (c == code || this->table_.bit[c] != best) continue;
    ESP_LOGW(TAG, "bit %s was learned for code %d, now for code %d", b, c, code);
    this->table_.bit[c] = NO_BIT;
    if (c < MAX_OUTPUT) this->light_published_[c] = -1;
  }
  bool was = this->table_.bit[code] != NO_BIT;
  this->table_.bit[code] = best;
  if (code < MAX_OUTPUT) this->light_published_[code] = -1;   // publish again
  this->save_table_();
  this->publish_learning_state_();
  this->publish_lights_();
  if (code < MAX_OUTPUT)
    this->learning_status_("%s (code %d) learned: bit %s%s", this->output_text_(code).c_str(), code, b,
                           was ? " (was different)" : "");
  else
    this->learning_status_("code %d learned: bit %s (no switch: only outputs 1-%d)", code, b, MAX_OUTPUT);
}

void Dmi::learning_status_(const char *fmt, ...) {
  char buf[160];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  ESP_LOGI(TAG, "learning: %s", buf);
  if (this->learning_status_s_ != nullptr) this->learning_status_s_->publish_state(buf);
}

void Dmi::bit_text_(uint16_t id, char *buf, size_t n) {
  snprintf(buf, n, "%d.%d.%d", id >> 10, (id >> 3) & 0x7F, id & 7);   // frametype.value.bit
}

void Dmi::save_table_() {
  if (!this->pref_.save(&this->table_)) ESP_LOGW(TAG, "learning table not saved");
}

// "1-12, 14" for the outputs that have a bit, and for the codes that came from a wall button
void Dmi::publish_learning_state_() {
  for (int kind = 0; kind < 2; kind++) {
    text_sensor::TextSensor *ts = kind == 0 ? this->learned_s_ : this->known_s_;
    if (ts == nullptr) continue;
    std::string r;
    int n = kind == 0 ? MAX_OUTPUT : MAX_CODE, extra = kind == 0 ? 1 : 0;
    auto in = [&](int c) {
      return kind == 0 ? this->table_.bit[c] != NO_BIT : this->is_known_(c);
    };
    for (int c = 0; c < n; c++) {
      if (!in(c)) continue;
      int e = c;
      while (e + 1 < n && in(e + 1)) e++;
      if (!r.empty()) r += ", ";
      r += std::to_string(c + extra);
      if (e > c) r += "-" + std::to_string(e + extra);
      c = e;
    }
    ts->publish_state(r.empty() ? "none" : r);
  }
}

void Dmi::set_learning(bool on) {
  this->learning_ = on;
  if (this->learning_sw_ != nullptr) this->learning_sw_->publish_state(on);
  ESP_LOGI(TAG, "learning mode %s", on ? "on" : "off (table frozen)");
}

void Dmi::clear_learning_table() {
  memset(&this->table_, 0, sizeof(this->table_));
  this->table_.version = 1;
  for (int c = 0; c < MAX_CODE; c++) this->table_.bit[c] = c < MAX_OUTPUT ? this->start_bit_[c] : NO_BIT;
  memset(this->stat_, 0, sizeof(this->stat_));
  for (auto &p : this->pending_) p.code = -1;
  for (int o = 0; o < MAX_OUTPUT; o++) this->light_published_[o] = -1;
  this->save_table_();
  this->publish_learning_state_();
  this->publish_lights_();
  this->learning_status_("learning table cleared: press every wall button twice (on and off)");
}

// ===================================================================== entities

void DmiOutput::write_state(bool state) {
  int current = this->parent_->light_state(this->output_);
  if (current < 0) {
    ESP_LOGW(TAG, "output %d: not learned yet or no RS485 yet, nothing done", this->output_);
    return;
  }
  if ((current == 1) == state) {
    this->publish_state(state);
    return;
  }
  // a short press toggles the output; the new state comes back via RS485
  if (!this->parent_->press(this->output_ - 1, 0)) this->publish_state(current == 1);
}

void DmiTransmit::write_state(bool state) { this->parent_->set_transmit(state); }

void DmiButton::press_action() { this->parent_->press(this->code_, 0); }

void DmiLearning::write_state(bool state) { this->parent_->set_learning(state); }

void DmiClearLearning::press_action() { this->parent_->clear_learning_table(); }

}  // namespace esphome::dmi
