// MT7921AU (MT7961 / MT7972) receive backend for macOS, built on BirriaSDR (MIT).
// Presents the same BankSink IQ stream as wsdr::Receiver so PlayRX's existing
// scan / watch / HDZero / fpvDROID / analyser chain works unchanged.
#pragma once
#include <cstdint>
#include <memory>
#include <string>

#include "receiver.h"  // wsdr::RxSettings, RxCaps, RxStatus, BankSink, Logger_t

namespace arx {

// MediaTek MT7961/MT7921AU generic USB ID and the qualified COMFAST board ID.
constexpr uint16_t kPidMt7921 = 0x7961;   // 0E8D:7961
constexpr uint16_t kPidMt7961 = 0x6211;   // 3574:6211 (COMFAST MT7961 / MT7972)
inline bool is_mt7921_pid(uint16_t pid) { return pid == kPidMt7921 || pid == kPidMt7961; }

class Mt7921Stream {
public:
  explicit Mt7921Stream(Logger_t log);
  ~Mt7921Stream();
  Mt7921Stream(const Mt7921Stream &) = delete;
  Mt7921Stream &operator=(const Mt7921Stream &) = delete;

  void open(uint16_t pid, const wsdr::RxSettings &initial, int bus, const std::string &port);
  void close();
  wsdr::RxCaps caps() const { return _caps; }
  void start(wsdr::BankSink sink);
  void stop();
  void set(const wsdr::RxSettings &s);
  void reprogram();
  wsdr::RxStatus status() const;

private:
  struct Impl;
  std::unique_ptr<Impl> _p;
  wsdr::RxCaps _caps;
};

}  // namespace arx
