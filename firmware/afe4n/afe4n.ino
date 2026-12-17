// Plantae AFE4N prototype: 4 plants + 1 calibration slot on ONE node (8 mux channels).
// STATUS: written against the datasheets, NOT compiled and NOT run on hardware. Needs: ESP32 Arduino core 3.x.
// Hardware: sheets 1-3 in design/ads131m02_afe/schematic. Pins: design/ads131m02_afe/pinmap.md.
#include <Arduino.h>
#include <SPI.h>
#include "driver/i2s_std.h"
#include "afe_dsp.h"
#include "ads131m02.h"

// ---- pins (proposed; check against your DevKit) ----
static const int PIN_SCLK = 41, PIN_MOSI = 40, PIN_MISO = 39, PIN_CS = 38, PIN_DRDY = 4, PIN_CLKIN = 6;
static const int PIN_BCK = 1, PIN_LRCK = 2, PIN_DIN = 7;
static const int PIN_A0 = 42, PIN_A1 = 47, PIN_A2 = 21;
// ---- measurement constants (match model.py) ----
static const double FS = 31250.0, WINDOW_S = 0.3, RF_NOM = 100e3, RCAL = 100e3, CP_F = 10e-12 /*bench-measure this!*/;
static const size_t N = size_t(FS * WINDOW_S);
static const int N_PLANTS = 4, CAL_SLOT = 7;
static const double FREQS[] = {30, 100, 300, 1000, 3000, 5000};   // limit ~5 kHz (see report)
static const int N_F = sizeof(FREQS) / sizeof(FREQS[0]);

static volatile bool drdy = false;
static double *vd = nullptr, *vt = nullptr;
static volatile double dds_freq = 0, dds_amp = 0;      // written by loop, read by the I2S task
static i2s_chan_handle_t tx = nullptr;
static afe::cplx calK[N_F];

void IRAM_ATTR onDrdy() { drdy = true; }

static void adsXfer(const uint8_t* out, uint8_t* in) {
  SPI.beginTransaction(SPISettings(8000000, MSBFIRST, SPI_MODE1));
  digitalWrite(PIN_CS, LOW);
  for (int i = 0; i < 12; i++) in[i] = SPI.transfer(out[i]);
  digitalWrite(PIN_CS, HIGH);
  SPI.endTransaction();
}
static uint16_t adsCmd(uint16_t cmd, uint16_t arg = 0) { uint8_t o[12], i[12]; ads131::build_command(o, cmd, arg); adsXfer(o, i); return (i[0] << 8) | i[1]; }
static void adsWrite(uint8_t reg, uint16_t v) { adsCmd(ads131::wreg(reg), v); uint8_t z[12] = {0}, i[12]; adsXfer(z, i); /* flush response */ }
static void adsSetup(int g0, int g1) {
  adsCmd(ads131::CMD_RESET); delay(5);
  adsWrite(ads131::REG_CLOCK, ads131::clock_reg(0));          // OSR 128 -> 31.25 kSPS at 8.0 MHz
  adsWrite(ads131::REG_GAIN, ads131::gain_reg(g0, g1));
}

static void i2sTask(void*) {                      // PCM5102A: 48 kHz, 32-bit stereo, DDS sine
  static int32_t buf[512]; double ph = 0;
  for (;;) {
    double step = 2 * M_PI * dds_freq / 48000.0, a = dds_amp * 2147483647.0;
    for (int i = 0; i < 256; i++) { int32_t s = int32_t(a * sin(ph)); buf[2 * i] = s; buf[2 * i + 1] = s; ph += step; if (ph > 2 * M_PI) ph -= 2 * M_PI; }
    size_t w; i2s_channel_write(tx, buf, sizeof(buf), &w, portMAX_DELAY);
  }
}
static void i2sBegin() {
  i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER); i2s_new_channel(&cc, &tx, nullptr);
  i2s_std_config_t sc = { .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(48000),
    .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
    .gpio_cfg = { .mclk = I2S_GPIO_UNUSED, .bclk = (gpio_num_t)PIN_BCK, .ws = (gpio_num_t)PIN_LRCK, .dout = (gpio_num_t)PIN_DIN, .din = I2S_GPIO_UNUSED } };
  i2s_channel_init_std_mode(tx, &sc); i2s_channel_enable(tx);
  xTaskCreatePinnedToCore(i2sTask, "i2s", 4096, nullptr, 5, nullptr, 1);
}

static void selectSlot(int s) { digitalWrite(PIN_A0, s & 1); digitalWrite(PIN_A1, (s >> 1) & 1); digitalWrite(PIN_A2, (s >> 2) & 1); delay(5); }

// Capture N simultaneous samples; returns false on timeout or clipping.
static bool capture(int g0, int g1, bool* clipped) {
  size_t n = 0; uint8_t z[12] = {0}, in[12]; *clipped = false; uint32_t t0 = millis();
  drdy = false; attachInterrupt(PIN_DRDY, onDrdy, FALLING);
  while (n < N && millis() - t0 < 2000) {
    if (!drdy) continue; drdy = false;
    adsXfer(z, in); ads131::Frame f = ads131::decode_frame(in);
    if (llabs(f.ch0) > 7550000 || llabs(f.ch1) > 7550000) *clipped = true;
    vd[n] = f.ch0 * ads131::lsb_volts(g0); vt[n] = f.ch1 * ads131::lsb_volts(g1); n++;
  }
  detachInterrupt(PIN_DRDY);
  return n == N;
}

// Measure one slot at one frequency -> raw impedance (before calibration). dds_amp is lowered if clipped.
static bool measure(int g0, int g1, double f, afe::cplx* zraw) {
  double fc = afe::coherent_freq(f, WINDOW_S); dds_freq = fc; delay(60);  // settle
  bool clip;
  for (int tries = 0; tries < 4; tries++) {
    if (!capture(g0, g1, &clip)) return false;
    if (!clip) break; dds_amp *= 0.5; delay(30);
  }
  if (clip) return false;
  afe::cplx a = afe::lockin(vd, N, FS, fc), b = afe::lockin(vt, N, FS, fc);
  *zraw = afe::raw_impedance(a, b, RF_NOM); return true;
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_CS, OUTPUT); digitalWrite(PIN_CS, HIGH); pinMode(PIN_DRDY, INPUT);
  pinMode(PIN_A0, OUTPUT); pinMode(PIN_A1, OUTPUT); pinMode(PIN_A2, OUTPUT);
  // 8.0 MHz CLKIN from LEDC (80 MHz / 10). VERIFY with a scope; fallback: an 8.192 MHz can oscillator.
  ledcAttach(PIN_CLKIN, 8000000, 3); ledcWrite(PIN_CLKIN, 4);
  SPI.begin(PIN_SCLK, PIN_MISO, PIN_MOSI, PIN_CS);
  vd = (double*)ps_malloc(N * sizeof(double)); vt = (double*)ps_malloc(N * sizeof(double));
  i2sBegin(); dds_amp = 0.02; adsSetup(8, 4);
  Serial.println("{\"event\":\"afe4n_boot\",\"note\":\"prototype, not validated on hardware\"}");
}

void loop() {
  if (!vd || !vt) { delay(1000); return; }
  // 1. calibrate on the dummy-load slot
  selectSlot(CAL_SLOT);
  for (int k = 0; k < N_F; k++) { afe::cplx z; if (measure(8, 4, FREQS[k], &z)) calK[k] = afe::make_k(z, afe::coherent_freq(FREQS[k], WINDOW_S), CP_F, RCAL); else calK[k] = 0; }
  // 2. plants
  for (int p = 0; p < N_PLANTS; p++) {
    selectSlot(p);
    Serial.printf("{\"plant\":%d,\"spectrum\":[", p);
    for (int k = 0; k < N_F; k++) {
      afe::cplx z; double f = afe::coherent_freq(FREQS[k], WINDOW_S);
      bool ok = calK[k] != afe::cplx(0, 0) && measure(8, 4, FREQS[k], &z);
      if (ok) { afe::Reading r = afe::to_reading(f, afe::apply_k(z, f, CP_F, calK[k])); Serial.printf("%s{\"f\":%.1f,\"mag\":%.1f,\"ph\":%.3f}", k ? "," : "", r.f, r.mag, r.phase_deg); }
      else Serial.printf("%s{\"f\":%.1f,\"err\":1}", k ? "," : "", f);
    }
    Serial.println("]}");
  }
  dds_amp = 0.02;
  // TODO(LoRa): pack with lora_packet.h (8 bytes per plant) and send via the chosen radio.
  delay(60000);
}
