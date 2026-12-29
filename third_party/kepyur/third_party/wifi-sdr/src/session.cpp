// SPDX-License-Identifier: GPL-2.0-only
#include "session.h"
#include "receiver.h" // model_pid

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

#include "UsbOpen.h"
#include "WiFiDriver.h"

namespace wsdr {

// fpvDROID: whether the link is SuperSpeed. libusb asks the kernel, and for a device opened from an fd (Android) it
// can only do so with USBDEVFS_GET_SPEED, which older kernels lack (an LG G7 on Android 10, kernel 4.9): the speed
// comes back unknown. Taken as USB 2, a SuperSpeed link then got 4096-byte EP0 block writes (the USB 2 size in
// Reg), which the chip stalls: LIBUSB_ERROR_PIPE at the streamer's first block, every start. The descriptors say it
// then: a bulk endpoint's packets are 1024 bytes only at SuperSpeed (512 at high speed), and a USB 3 device reports
// bcdUSB 0x0300 or above only while it runs at SuperSpeed (0x0210 at high speed).
static bool superspeed_link(libusb_device_handle *h) {
  libusb_device *d = libusb_get_device(h);
  const int sp = libusb_get_device_speed(d);
  if (sp != LIBUSB_SPEED_UNKNOWN)
    return sp >= LIBUSB_SPEED_SUPER;
  const int mps = libusb_get_max_packet_size(d, 0x84); // the bulk-IN the streams read
  libusb_device_descriptor dd{};
  const bool ss = mps > 0 ? mps >= 1024 : libusb_get_device_descriptor(d, &dd) == 0 && dd.bcdUSB >= 0x0300;
  std::fprintf(stderr, "usb: the kernel does not give the link speed; USB %d from the descriptors (bulk-IN packets %d)\n",
               ss ? 3 : 2, mps);
  return ss;
}

static ChannelWidth_t width_of(int bw) {
  switch (bw) {
  case 40: return CHANNEL_WIDTH_40;
  case 80: return CHANNEL_WIDTH_80;
  default: return CHANNEL_WIDTH_20;
  }
}

Session::Session(Logger_t logger) : _log(std::move(logger)), _s(_log) {}

Session::~Session() {
  // fpvDROID: the USB 3 link may sleep again once the session is over (open()). Best effort: the adapter may be gone.
  if (_reg) {
    try {
      allow_link_sleep(true);
    } catch (...) {
    }
  }
  _reg.reset();
  _s.close();
}

void Session::allow_link_sleep(bool allow) {
  if (_ss && _chip == "RTL8822B")
    _reg->m8(0xFF08, 0x18, allow ? 0x18 : 0);
}

void Session::open(const OpenOpts &o) {
  if (!o.pid)
    throw std::invalid_argument("pid required");
  libusb_context *ctx = nullptr;
  if (o.sys_fd >= 0) // no bus scan (Android: the app may only touch the device it was granted)
    libusb_set_option(nullptr, LIBUSB_OPTION_NO_DEVICE_DISCOVERY);
  if (libusb_init(&ctx) < 0)
    throw std::runtime_error("libusb_init failed");
  _s.adopt_context(ctx);
  libusb_device_handle *h = nullptr;
  if (o.sys_fd >= 0) {
    const int rc = libusb_wrap_sys_device(ctx, static_cast<intptr_t>(o.sys_fd), &h);
    if (rc != 0)
      throw OpenError(OpenError::Other, std::string("libusb_wrap_sys_device: ") + libusb_error_name(rc));
    libusb_device_descriptor d{};
    if (libusb_get_device_descriptor(libusb_get_device(h), &d) != 0 ||
        (o.any_board ? model_pid(d.idVendor, d.idProduct) != o.pid : d.idProduct != o.pid)) {
      libusb_close(h);
      throw OpenError(OpenError::NotFound, "the fd is not the requested adapter");
    }
  } else {
    libusb_device **list = nullptr;
    const ssize_t n = libusb_get_device_list(ctx, &list);
    int rc = LIBUSB_ERROR_NOT_FOUND;
    for (ssize_t i = 0; i < n && rc == LIBUSB_ERROR_NOT_FOUND; i++) {
      libusb_device_descriptor d{};
      if (libusb_get_device_descriptor(list[i], &d) != 0 ||
          (o.any_board ? model_pid(d.idVendor, d.idProduct) != o.pid : d.idVendor != o.vid || d.idProduct != o.pid))
        continue;
      if (o.bus >= 0 && libusb_get_bus_number(list[i]) != o.bus)
        continue;
      if (!o.port.empty()) {
        uint8_t ports[8];
        const int np = libusb_get_port_numbers(list[i], ports, sizeof ports);
        std::string p;
        for (int k = 0; k < np; k++)
          p += (k ? "." : "") + std::to_string(ports[k]);
        if (p != o.port)
          continue;
      }
      rc = libusb_open(list[i], &h);
    }
    if (list)
      libusb_free_device_list(list, 1);
    if (rc == LIBUSB_ERROR_NOT_FOUND)
      throw OpenError(OpenError::NotFound, "adapter not found");
    if (rc == LIBUSB_ERROR_ACCESS)
      throw OpenError(OpenError::Permission, "permission denied opening the adapter (udev rule missing?)");
    if (rc != 0)
      throw OpenError(OpenError::Other, std::string("libusb_open: ") + libusb_error_name(rc));
  }
  std::shared_ptr<devourer::UsbDeviceLock> lock;
  _iface = devourer::find_wifi_interface(h);
  if (devourer::claim_interface_then_reset(h, _iface, _log, o.reset, lock) != 0) {
    _s.adopt_handle(h);
    throw OpenError(OpenError::Busy, "claim failed (adapter busy?)");
  }
  _s.adopt_handle(h);
  _s.adopt_lock(lock);
  _ss = superspeed_link(h);

  devourer::DeviceConfig cfg;
  cfg.tuning.thermal_track = o.thermal_track;
  // Jaguar3 (8822C/E): devourer starts a coex/phydm runtime thread after bring-up that keeps a bulk-IN
  // read posted (it steals C2H packets from our reader) and rewrites DIG/IGI every ~2 s. All wifi-sdr
  // users own bulk-IN and want fixed gain. The switch (tuning.j3_runtime_thread, OpenIPC/devourer#498)
  // is required: the pinned devourer (external/devourer) has it, and a build without it must fail.
  cfg.tuning.j3_runtime_thread = false;
  // Play League: Jaguar2 (8812BU/8822BU) init-time firmware register offload. The PHY tables (~44k table
  // words) go to the chip as ~2800 batched commands the firmware replays, instead of one USB control transfer
  // per write, which costs ~1-2 ms apiece under WinUSB. Measured on an 8812BU (Windows 11, USB 3): bring-up
  // 47 s -> 11 s, same IQK result, same noise floor, same video lock (60 fps, 0.96). 1 = BB + AGC tables,
  // 3 = also the RF tables; devourer re-applies the tables directly if the offload fails. On by default on
  // Windows only (Linux / macOS bring up in ~3-5 s and are untested with it). WSDR_FW_TABLE_OFLD overrides
  // (0 = off).
#ifdef _WIN32
  cfg.tuning.fw_table_offload = 3;
#endif
  if (const char *e = std::getenv("WSDR_FW_TABLE_OFLD")) cfg.tuning.fw_table_offload = std::atoi(e);
  WiFiDriver driver(_log);
  auto dev = driver.CreateRadio(h, ctx, lock, cfg);
  if (!dev)
    throw std::runtime_error("CreateRadio failed");
  _s.adopt_device(std::move(dev));
  _chip = radio()->GetAdapterCaps().chip_name;
  radio()->InitWrite(SelectedChannel{.Channel = static_cast<uint8_t>(o.channel),
                                     .ChannelOffset = static_cast<uint8_t>(o.bw > 20 ? 1 : 0),
                                     .ChannelWidth = width_of(o.bw)});
  _reg = std::make_unique<Reg>(h, _ss);
  // fpvDROID (wifi-sdr's FINDINGS "USB 3 link sleep"): between two banks a USB 3 host may put the link to sleep (U1, U2).
  // Waking it takes time out of the next bank, and one wake-up in ~2400 fails, which resets the port. With these
  // bits clear the chip refuses and the link stays awake. (A USB reset sets them again: after the bring-up, every open.)
  allow_link_sleep(false);
}

void Session::tune(int channel, int bw) {
  radio()->SetMonitorChannel(SelectedChannel{.Channel = static_cast<uint8_t>(channel),
                                             .ChannelOffset = static_cast<uint8_t>(bw > 20 ? 1 : 0),
                                             .ChannelWidth = width_of(bw)});
  // The 8822B RF synth re-latches its channel state only on a change of RF18's channel byte (devourer's
  // set_channel_bw, the 5/10 MHz comment). A width change on the same central channel (40 MHz at primary
  // 152 -> 20 MHz at 154: both 154) rewrites only the BW bits, and RX stays deaf until the next channel
  // change. MEASURED on an 8812BU: path-A RMS 2.9 after the 40 -> 20 switch, 158 with this edge. So every
  // retune writes a different channel byte first, then the real value, on both paths (3-wire LSSI writes
  // as devourer's rf_write; RF18 read back through the direct window).
  if (_chip == "RTL8822B") {
    for (int path = 0; path < 2; path++) {
      const uint16_t lssi = path ? 0x0E90 : 0x0C90;
      const uint32_t rf18 = _reg->r32(static_cast<uint16_t>((path ? 0x2C00 : 0x2800) + (0x18 << 2))) & 0xFFFFFu;
      const uint32_t alt = (rf18 & ~0xFFu) | ((rf18 & 0xFF) == 1 ? 2u : 1u);
      _reg->w32(lssi, (0x18u << 20) | alt);
      _reg->w32(lssi, (0x18u << 20) | rf18);
    }
  }
}

bool Session::link_back(const std::string &fault) {
  const auto t0 = std::chrono::steady_clock::now();
  const bool back = answers_again([&] { return _reg->alive(); });
  const auto took = std::chrono::steady_clock::now() - t0;
  if (took >= kLinkAsk) // (after most faults the chip answers at once: nothing to say)
    std::fprintf(stderr, "session: %s: %s %lld ms\n", fault.c_str(),
                 back ? "the chip answers after" : "no answer from the chip in",
                 static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(took).count()));
  return back;
}

bool Session::port_reset() { return _ss && _chip == "RTL8822B" && (_reg->r8(0xFF08) & 0x18); }

bool Session::relink(bool stalled) {
  bool reset = false;
  int rc;
  try {
    reset = port_reset();
    allow_link_sleep(false);
#ifdef _WIN32
    if (!reset && !stalled)
      return false;
#else
    (void)stalled;
#endif
    rc = libusb_set_interface_alt_setting(handle(), _iface, 0);
  } catch (const UsbError &e) { // (it has failed again: the next start finds out)
    rc = e.code;
  }
  std::fprintf(stderr, "session: %sinterface selected again (libusb %d)\n",
               reset ? "the USB port was reset under the adapter; " : "", rc);
  return reset;
}

} // namespace wsdr
