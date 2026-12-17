# afe4n - 4-plant prototype firmware (4-needle bioimpedance)
Tested on the host only: `g++ -std=c++17 -I firmware/afe4n tests/test_afe4n.cpp -o /tmp/t && /tmp/t`
- `afe_dsp.h` lock-in (Blackman), impedance, Cp compensation, calibration (unit-tested)
- `ads131m02.h` registers/frames from TI SBAS853A (unit-tested for constants and decoding only)
- `lora_packet.h` 8 bytes per plant
- `afe4n.ino` hardware glue: NOT compiled, NOT run. Unverified: LEDC 8 MHz CLKIN, SPI mode 1, I2S/DDS, drive amplitude, CP_F (measure the real sense capacitance), mux wiring.
Not done: LoRa radio, Supabase ingest, hub-to-website, baseline/anomaly logic, sleep/solar.
