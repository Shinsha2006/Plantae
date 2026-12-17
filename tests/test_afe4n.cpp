// Host tests for firmware/afe4n. Build: g++ -std=c++17 -O1 -Wall -I firmware/afe4n tests/test_afe4n.cpp -o /tmp/test_afe4n
#include "afe_dsp.h"
#include "ads131m02.h"
#include "lora_packet.h"
#include <cstdio>
#include <cstdlib>
#include <random>
using namespace afe;
static int fails = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); fails++; } } while (0)
static bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

int main() {
  const double fs = 31250.0, T = 0.3; const size_t N = size_t(fs * T);
  std::mt19937 rng(7); std::normal_distribution<double> g(0, 1);

  // 1. lock-in with big mains pickup (10x the wanted amplitude), ADC noise, 20 ppm clock offset between DAC and reference
  for (double f0 : {30.0, 300.0, 1000.0, 5000.0}) {
    double f = coherent_freq(f0, T);
    std::vector<double> x(N), y(N);
    for (size_t i = 0; i < N; i++) {
      double t = i / fs;
      double mains = 10.0 * std::cos(2 * kPi * 50.2 * t + 1.0);
      x[i] = std::cos(2 * kPi * f * t + 0.7) + mains + 1e-4 * g(rng);
      y[i] = 0.5 * std::cos(2 * kPi * f * t + 0.2) + 7.0 * std::cos(2 * kPi * 50.2 * t + 2.0) + 1e-4 * g(rng);
    }
    double fr = f * (1 + 20e-6);
    cplx r = lockin(x.data(), N, fs, fr) / lockin(y.data(), N, fs, fr);
    // expected ratio 2 at phase +0.5 rad
    double merr = std::fabs(std::abs(r) / 2.0 - 1.0), perr = std::fabs(std::arg(r) - 0.5) * 180 / kPi;
    printf("lockin f=%6.1f  mag err %.4f %%  phase err %.4f deg\n", f, 100 * merr, perr);
    CHECK(merr < 0.002 && perr < 0.15, "lock-in ratio within 0.2 % / 0.15 deg despite 10x mains");
  }

  // 2. compensation inverts sense-capacitance loading; calibration closes
  {
    double f = 12800, cp = 16e-12; cplx zt(40e3, -15e3);
    cplx loaded = 1.0 / (1.0 / zt - cplx(0, 2 * kPi * f * cp));
    cplx back = compensate_cp(loaded, f, cp);
    CHECK(std::abs(back - zt) / std::abs(zt) < 1e-12, "compensate_cp inverts loading");
    // dummy 100k measured with a 1.5 % gain / 0.8 deg chain error, same error on the plant -> calibration removes it
    cplx chain = std::polar(1.015, 0.8 * kPi / 180);
    cplx zd_raw = chain * 100e3, zp_raw = chain * zt;
    cplx k = make_k(zd_raw, f, 0.0, 100e3);
    cplx est = apply_k(zp_raw, f, 0.0, k);
    CHECK(std::abs(est - zt) / std::abs(zt) < 1e-12, "calibration removes a common chain error");
  }

  // 3. ADS131M02 constants and frame decoding (values from the datasheet tables)
  CHECK(ads131::rreg(0x01) == 0xA080, "RREG STATUS word");
  CHECK(ads131::wreg(0x03) == 0x6180, "WREG CLOCK word");
  CHECK(ads131::clock_reg(0) == 0x0302, "CLOCK: OSR 128, HR mode, both channels");
  CHECK(ads131::gain_reg(8, 4) == 0x0023, "GAIN: ch0 x8, ch1 x4");
  CHECK(near(ads131::data_rate(8e6, 128), 31250.0, 1e-9), "8 MHz CLKIN, OSR 128 = 31.25 kSPS");
  uint8_t fr[12] = {0x05, 0x00, 0x00, 0x7F, 0xFF, 0xFF, 0x80, 0x00, 0x00, 0, 0, 0};
  ads131::Frame f = ads131::decode_frame(fr);
  CHECK(f.response == 0x0500 && f.ch0 == 8388607 && f.ch1 == -8388608, "24-bit sign extension");
  CHECK(near(ads131::lsb_volts(8) * 8388608.0, 0.15, 1e-12), "full scale at gain 8 = 150 mV");
  uint8_t cmd[12]; ads131::build_command(cmd, ads131::CMD_RESET);
  CHECK(cmd[0] == 0x00 && cmd[1] == 0x11 && cmd[11] == 0, "RESET command frame");
  CHECK(pick_gain(0.07) == 8 && pick_gain(0.2) == 4 && pick_gain(0.6) == 1, "auto gain");

  // 4. LoRa packet
  lorapkt::PlantRec r{12, lorapkt::WATCH, 123450.0, 41230.0, -17.34}, d;
  uint8_t buf[8]; lorapkt::encode(r, buf); d = lorapkt::decode(buf);
  CHECK(d.id == 12 && d.status == lorapkt::WATCH && near(d.z_lo_ohm, 123450, 10) && near(d.z_hi_ohm, 41230, 10) && near(d.phase_hi_deg, -17.34, 0.01), "packet round trip");
  CHECK(lorapkt::plants_per_frame(51) == 6 && lorapkt::plants_per_frame(222) == 27, "plants per frame");

  printf(fails ? "\n%d FAILED\n" : "\nall afe4n tests passed\n", fails);
  return fails ? 1 : 0;
}
