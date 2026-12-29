// SPDX-License-Identifier: GPL-2.0-only
// Device session: open + claim the adapter, bring it up with devourer (power, firmware, MAC/BB/RF
// tables, calibration, channel), then hand out raw register access for the SDR work.
// Teardown order is devourer's DeviceSession contract: radio -> interface -> handle -> context.
#pragma once

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>

#include "DeviceSession.h"
#include "IRadio.h"
#include "logger.h"
#include "rtlreg.h"

namespace wsdr {

struct OpenOpts {
  uint16_t vid = 0x0bda;
  uint16_t pid = 0;   // required
  bool any_board = false; // pid is an adapter (model_pid, receiver.h): any USB id that is one (vid unused)
  int bus = -1;       // optional: only the adapter on this USB bus ...
  std::string port;   // ... and port path ("1", "1.2"); empty = any
  int channel = 36;
  int bw = 20;        // 20 / 40 / 80
  bool reset = true;  // libusb_reset_device before claim (devourer default)
  bool thermal_track = true; // devourer's ~2 s RF thermal tick; off for timing-critical probes
  int sys_fd = -1;    // >= 0: an already-open usbfs fd (Android UsbDeviceConnection.getFileDescriptor()),
                      // wrapped with libusb_wrap_sys_device instead of scanning the bus (vid/pid/bus/port
                      // unused). The caller keeps the fd open for the session's lifetime.
};

// Session::open failures the caller can act on (e.g. "install the udev rule" for Permission).
struct OpenError : std::runtime_error {
  enum Kind { NotFound, Permission, Busy, Other } kind;
  OpenError(Kind k, const std::string &what) : std::runtime_error(what), kind(k) {}
};

class Session {
public:
  explicit Session(Logger_t logger);
  ~Session();
  // Open, claim, CreateRadio, InitWrite(channel). Throws OpenError (not found / permission / busy) or
  // std::runtime_error (bring-up failure).
  void open(const OpenOpts &o);
  IRadio *radio() const { return _s.device(); }
  libusb_device_handle *handle() const { return _s.handle(); }
  libusb_context *context() const { return _s.context(); }
  Reg &reg() { return *_reg; }
  bool superspeed() const { return _ss; }
  std::string chip() const { return _chip; }
  // Retune via devourer (full SetMonitorChannel path).
  void tune(int channel, int bw = 20);
  // fpvDROID: after a fault (`fault`, for the log): whether the chip answers, given kLinkBack to come back
  // (answers_again). False: the adapter is lost.
  bool link_back(const std::string &fault);
  // fpvDROID: after a fault, once the chip answers: what open() set up on the link, set up again, with the adapter
  // open. Only with no transfer posted.
  // - The chip is told to refuse the link's sleep, which a port reset lets it do again.
  // - The claimed interface is selected again (its alternate setting 0, the only one it has), which has the host set
  //   up its end of the pipes anew. Play RX: on Windows only after a port reset or an RX-DMA stall (`stalled`): other
  //   faults there start again without it.
  // Returns port_reset(), as it was before.
  bool relink(bool stalled = true);
  // fpvDROID: whether the host has reset the adapter's port since open() or the last relink(). The chip says so
  // itself: a USB reset sets the bits of 0xFF08 that both clear. Known of the 8822B on USB 3 only: false elsewhere.
  // One register read; only between stream runs.
  bool port_reset();

private:
  // fpvDROID: 0xFF08 bits 3-4, the 8822B's acceptance of the host's U1 / U2 requests on a USB 3 link: refused by open()
  // (why: there), allowed again by the destructor. Nothing on other chips or at USB 2.
  void allow_link_sleep(bool allow);
  int _iface = 0; // fpvDROID: the interface claimed at open (relink())
  Logger_t _log;
  devourer::DeviceSession _s;
  std::unique_ptr<Reg> _reg;
  bool _ss = false;
  std::string _chip;
};

} // namespace wsdr
