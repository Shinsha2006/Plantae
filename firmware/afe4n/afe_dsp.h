// Plantae 4-needle AFE: portable DSP (no Arduino dependency, unit-tested on the host).
// Model assumptions come from design/ads131m02_afe/model.py. NOT yet validated on hardware.
#pragma once
#include <complex>
#include <cmath>
#include <cstdint>
#include <vector>

namespace afe {
using cplx = std::complex<double>;
constexpr double kPi = 3.14159265358979323846;

// Blackman-windowed lock-in (better mains rejection than Hann at 30 Hz). x holds N samples at fs. Returns the complex peak amplitude at f.
// Use an integer number of cycles in the window (T*f integer).
inline cplx lockin(const double* x, size_t n, double fs, double f) {
  cplx acc(0, 0); double wsum = 0;
  for (size_t i = 0; i < n; i++) {
    double a = 2 * kPi * i / (n - 1); double w = 0.42 - 0.5 * std::cos(a) + 0.08 * std::cos(2 * a);
    double ph = -2 * kPi * f * i / fs;
    acc += w * x[i] * cplx(std::cos(ph), std::sin(ph));
    wsum += w;
  }
  return 2.0 * acc / wsum;
}

// Z (ohm) from the two simultaneous channels: Vdiff (sense pair) and Vtia (current channel).
// vtia = -I*Zf, so Z = Rf * (-Vdiff / Vtia). Both channels use the same reference, so clock offset cancels.
inline cplx raw_impedance(cplx vdiff, cplx vtia, double rf_nominal) { return rf_nominal * (-vdiff / vtia); }

// Remove the loading of the sense input capacitance at node C (known, from design/bench). Z' = 1/(1/Z + jwC).
inline cplx compensate_cp(cplx z, double f, double cp_farad) {
  return 1.0 / (1.0 / z + cplx(0, 2 * kPi * f * cp_farad));
}

// One calibration point per frequency: measured through the same chain with the 3x100k dummy load.
// K = Rcal_nominal / compensated measurement of the dummy. Apply K to every plant reading at that frequency.
struct CalPoint { double f; cplx k; };
inline cplx make_k(cplx z_dummy_raw, double f, double cp_farad, double rcal_nominal) {
  return rcal_nominal / compensate_cp(z_dummy_raw, f, cp_farad);
}
inline cplx apply_k(cplx z_raw, double f, double cp_farad, cplx k) { return k * compensate_cp(z_raw, f, cp_farad); }

struct Reading { double f, mag, phase_deg; };
inline Reading to_reading(double f, cplx z) { return { f, std::abs(z), std::arg(z) * 180.0 / kPi }; }

// Coherent frequency: integer number of cycles in the window.
inline double coherent_freq(double f, double window_s) { double n = std::round(f * window_s); if (n < 1) n = 1; return n / window_s; }

// Pick the largest PGA gain from {1,4,8} so that the peak stays within 70 % of full scale (FSR = 1.2 V / gain).
inline int pick_gain(double peak_volts) { const int g[3] = {8, 4, 1}; for (int i = 0; i < 3; i++) if (peak_volts <= 0.7 * 1.2 / g[i]) return g[i]; return 1; }
}  // namespace afe
