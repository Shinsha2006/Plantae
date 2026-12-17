// Compact per-plant LoRa payload: 8 bytes per plant. Raw spectra stay on the hub (SD card).
// Layout: id(1) status(1) |Z|@lo (u16, 10 ohm steps) |Z|@hi (u16, 10 ohm steps) phase@hi (i16, 0.01 deg)  -> 8 bytes
#pragma once
#include <cstdint>
#include <cmath>
namespace lorapkt {
enum Status : uint8_t { OK = 0, NO_BASELINE = 1, WATCH = 2, ALERT = 3, SENSOR_FAULT = 4 };
struct PlantRec { uint8_t id; uint8_t status; double z_lo_ohm, z_hi_ohm, phase_hi_deg; };
inline void put16(uint8_t* p, uint16_t v) { p[0] = v >> 8; p[1] = v & 0xFF; }
inline uint16_t get16(const uint8_t* p) { return (uint16_t(p[0]) << 8) | p[1]; }
inline uint16_t q_z(double ohm) { double v = std::round(ohm / 10.0); return v < 0 ? 0 : (v > 65535 ? 65535 : uint16_t(v)); }
inline void encode(const PlantRec& r, uint8_t* out) {
  out[0] = r.id; out[1] = r.status; put16(out + 2, q_z(r.z_lo_ohm)); put16(out + 4, q_z(r.z_hi_ohm));
  double ph = std::round(r.phase_hi_deg * 100.0); if (ph > 32767) ph = 32767; if (ph < -32768) ph = -32768;
  put16(out + 6, uint16_t(int16_t(ph))); }
inline PlantRec decode(const uint8_t* in) { PlantRec r; r.id = in[0]; r.status = in[1]; r.z_lo_ohm = get16(in + 2) * 10.0; r.z_hi_ohm = get16(in + 4) * 10.0; r.phase_hi_deg = int16_t(get16(in + 6)) / 100.0; return r; }
// Max plants per LoRa frame for a given payload limit (minus a 2-byte header: hub id + sequence).
inline int plants_per_frame(int payload_limit) { return (payload_limit - 2) / 8; }
}  // namespace lorapkt
