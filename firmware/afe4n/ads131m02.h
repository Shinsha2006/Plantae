// ADS131M02 driver pieces: constants, frame builders/decoders. SPI transport is supplied by the caller.
// Constants taken from TI SBAS853A (Tables 8-11, 8-12, 8-17, 8-18). Mode 1 SPI (CPOL=0, CPHA=1) - VERIFY on the bench.
#pragma once
#include <cstdint>
#include <cstddef>
namespace ads131 {
constexpr uint16_t CMD_NULL = 0x0000, CMD_RESET = 0x0011, CMD_STANDBY = 0x0022, CMD_WAKEUP = 0x0033, CMD_LOCK = 0x0555, CMD_UNLOCK = 0x0655;
constexpr uint16_t RESET_RESPONSE = 0xFF22;
constexpr uint8_t REG_ID = 0x00, REG_STATUS = 0x01, REG_MODE = 0x02, REG_CLOCK = 0x03, REG_GAIN = 0x04, REG_CFG = 0x06,
                  REG_CH0_CFG = 0x09, REG_CH1_CFG = 0x0E;
inline uint16_t rreg(uint8_t addr, uint8_t n_minus_1 = 0) { return 0xA000 | (uint16_t(addr) << 7) | n_minus_1; }
inline uint16_t wreg(uint8_t addr, uint8_t n_minus_1 = 0) { return 0x6000 | (uint16_t(addr) << 7) | n_minus_1; }
// CLOCK: both channels on, TBM off, OSR bits (0=128,1=256,...), power mode 10 = high resolution.
inline uint16_t clock_reg(uint8_t osr_bits, bool turbo = false) { return 0x0300 | (turbo ? 0x20 : 0) | ((osr_bits & 7) << 2) | 0x02; }
// GAIN: PGAGAIN0 in bits 2:0, PGAGAIN1 in bits 6:4. Code 0..7 = gain 1,2,4,8,16,32,64,128.
inline uint8_t gain_code(int gain) { switch (gain) { case 1: return 0; case 2: return 1; case 4: return 2; case 8: return 3; case 16: return 4; case 32: return 5; case 64: return 6; default: return 7; } }
inline uint16_t gain_reg(int gain_ch0, int gain_ch1) { return uint16_t(gain_code(gain_ch0)) | (uint16_t(gain_code(gain_ch1)) << 4); }
// Data rate for fCLKIN with OSR: fmod = fclk/2, rate = fmod/OSR.
inline double data_rate(double fclk, int osr) { return fclk / 2.0 / osr; }

// 24-bit words, MSB first, sign-extend.
inline int32_t sign24(const uint8_t* p) { int32_t v = (int32_t(p[0]) << 16) | (int32_t(p[1]) << 8) | p[2]; return (v & 0x800000) ? (v - 0x1000000) : v; }
struct Frame { uint16_t response; int32_t ch0, ch1; };
// Default word size is 24 bits: frame = response + ch0 + ch1 + CRC word = 4 words x 3 bytes = 12 bytes.
inline Frame decode_frame(const uint8_t* b) { Frame f; f.response = (uint16_t(b[0]) << 8) | b[1]; f.ch0 = sign24(b + 3); f.ch1 = sign24(b + 6); return f; }
inline void build_command(uint8_t* out, uint16_t cmd, uint16_t arg = 0) {   // 12-byte frame, command left-justified in word 0
  for (int i = 0; i < 12; i++) out[i] = 0;
  out[0] = cmd >> 8; out[1] = cmd & 0xFF; out[3] = arg >> 8; out[4] = arg & 0xFF; }
// Volts per LSB: 24-bit, +-FSR = 1.2 V / gain (gain 1..128), full scale = 2^23 codes.
inline double lsb_volts(int gain) { return (1.2 / gain) / 8388608.0; }
}  // namespace ads131
