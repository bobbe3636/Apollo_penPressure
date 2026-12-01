/**
 * @file src/platform/windows/virtual_tablet.cpp
 * @brief Built-in virtual tablet (Wacom Intuos Pro M, Huion Inspiroy H640P) presented to Windows over USB/IP.
 *
 * The tablet is a USB/IP server on 127.0.0.1 that answers like a real Wacom: its descriptors,
 * the Wacom driver's feature-report handshake, and pen state encoded as the device's native
 * report (or the generic report 6 until the driver switches the tablet to its native mode).
 * usbip-win2 attaches it, the real Wacom driver binds, and applications get full pressure,
 * tilt, buttons, hover and Wintab. Port of vwacom.py.
 *
 * - Intuos Pro M (3rd gen, PTK-670; the default): a pen tablet, so the Wacom driver maps it to
 *   the whole desktop (every screen) with no setup, and it never pairs with, or shares settings
 *   with, a real Cintiq on the same PC. Descriptors from the public linuxwacom recording.
 * - Huion Inspiroy H640P: for a PC with the Huion driver instead of Wacom's (chosen
 *   automatically). A pen tablet too, so the Huion driver can map it to all monitors; from public
 *   data. The Huion driver reads its hidden strings (201 firmware, 200 parameters), which switches
 *   it to Huion's own reports; without that driver it is a standard HID pen (Windows Ink, 8192 levels).
 */
// platform includes
#include <winsock2.h>  // must precede Windows.h
#include <ws2tcpip.h>
#include <Windows.h>
#include <tlhelp32.h>

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

// local includes
#include "src/config.h"
#include "src/logging.h"
#include "virtual_tablet.h"
#include "virtual_tablet_descriptors_huion.h"
#include "virtual_tablet_descriptors_intuos.h"

namespace platf::virtual_tablet {
  using namespace std::literals;

  namespace {
    // ---------------------------------------------------------------- USB/IP
    constexpr uint16_t USBIP_VERSION = 0x0111;
    constexpr uint16_t OP_REQ_DEVLIST = 0x8005, OP_REP_DEVLIST = 0x0005;
    constexpr uint16_t OP_REQ_IMPORT = 0x8003, OP_REP_IMPORT = 0x0003;
    constexpr uint32_t CMD_SUBMIT = 1, CMD_UNLINK = 2, RET_SUBMIT = 3, RET_UNLINK = 4;
    constexpr uint32_t DIR_OUT = 0, DIR_IN = 1;
    constexpr uint32_t ST_OK = 0, ST_NODEV = 4;
    constexpr int32_t EPIPE_STATUS = -32, ECONNRESET_STATUS = -104;
    constexpr uint16_t USBIP_TCP_PORT = 47100;  ///< Our own port, so a usbipd on 3240 never conflicts
    constexpr const char *BUSID = "1-1";

    // ---------------------------------------------------------------- the tablet
    // A Pro Pen 2 of its own: the captured pen's serial (0x97800A01) made the Wacom driver ignore
    // the virtual pen once the real pen had been on a real tablet
    constexpr uint32_t PEN_SERIAL_LO = 0x5157A0D1, PEN_SERIAL_HI = 0x00100842;
    constexpr uint16_t TOOL_PRO_PEN2 = 0x0842, TOOL_PRO_PEN2_ERASER = 0x084A;

    // Intuos Pro M (3rd gen): report 30 (native) and report 6 (generic) ranges. The Wacom driver
    // maps the active area 397 counts inside each edge to the whole desktop (measured).
    constexpr int IPM_X_MAX = 52600, IPM_Y_MAX = 29600, IPM_P_MAX = 8191, IPM_DIST_MAX = 255, IPM_MARGIN = 397;
    constexpr int IPM_X_MAX_GENERIC = 26300, IPM_Y_MAX_GENERIC = 14800, IPM_P_MAX_GENERIC = 4095;
    constexpr const char *IPM_SERIAL = "4HHS1K1000713";
    // Huion Inspiroy H640P: Huion's report 0x08 (the ranges its string 200 gives the driver), and
    // the standard HID pen report 0x0A it sends until the Huion driver reads that string. Its pen
    // has no tilt (the report's tilt bytes stay 0, as the real one's)
    constexpr int HUION_X_MAX = 32000, HUION_Y_MAX = 20000, HUION_P_MAX = 8191;
    constexpr int HUION_X_MAX_GENERIC = 32767, HUION_Y_MAX_GENERIC = 32767;
    constexpr uint8_t PEN_BUTTON_TERTIARY = 0x04;  // LI_PEN_BUTTON_TERTIARY
    // Pen samples often arrive several at once (a VPN, the client's coalesced samples). They are
    // played out a little apart, as a tablet sends them, instead of keeping only the latest: each
    // is part of the stroke. Only a real backlog (the host can't keep up) merges motion.
    constexpr size_t MAX_QUEUED_REPORTS = 64;
    constexpr size_t MOTION_BACKLOG = 24;  // queued reports before motion is merged (about 50 ms)
    constexpr auto MOTION_SPACING = std::chrono::milliseconds(2);  // between two motion reports of a burst
    constexpr const char *TOKEN_ENV = "APOLLO_PEN_TOKEN";

    // ---------------------------------------------------------------- byte helpers
    void put8(std::vector<uint8_t> &v, uint8_t x) {
      v.push_back(x);
    }

    void put16be(std::vector<uint8_t> &v, uint16_t x) {
      v.push_back(x >> 8);
      v.push_back(x & 0xFF);
    }

    void put32be(std::vector<uint8_t> &v, uint32_t x) {
      for (int s = 24; s >= 0; s -= 8) {
        v.push_back((x >> s) & 0xFF);
      }
    }

    void put16le(std::vector<uint8_t> &v, uint16_t x) {
      v.push_back(x & 0xFF);
      v.push_back(x >> 8);
    }

    void put24le(std::vector<uint8_t> &v, uint32_t x) {
      v.push_back(x & 0xFF);
      v.push_back((x >> 8) & 0xFF);
      v.push_back((x >> 16) & 0xFF);
    }

    void put32le(std::vector<uint8_t> &v, uint32_t x) {
      for (int s = 0; s <= 24; s += 8) {
        v.push_back((x >> s) & 0xFF);
      }
    }

    uint32_t get32be(const uint8_t *p) {
      return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
    }

    uint16_t get16le(const uint8_t *p) {
      return uint16_t(p[0] | (p[1] << 8));
    }

    bool recv_exact(SOCKET s, uint8_t *buf, int n) {
      int got = 0;
      while (got < n) {
        int r = ::recv(s, (char *) buf + got, n - got, 0);
        if (r <= 0) {
          return false;
        }
        got += r;
      }
      return true;
    }

    bool send_all(SOCKET s, const std::vector<uint8_t> &data) {
      size_t sent = 0;
      while (sent < data.size()) {
        int r = ::send(s, (const char *) data.data() + sent, (int) (data.size() - sent), 0);
        if (r <= 0) {
          return false;
        }
        sent += r;
      }
      return true;
    }

    // ---------------------------------------------------------------- pen state
    struct pen_state_t {
      bool in_range = false;
      bool tip = false;
      uint8_t tool = LI_TOOL_TYPE_PEN;
      uint8_t buttons = 0;
      float x = 0.5f;
      float y = 0.5f;
      float pressure = 0.0f;
      float distance = 1.0f;
      int tilt_x = 0;
      int tilt_y = 0;

      void apply(const pen_input_t &pen, float px, float py) {
        if (pen.toolType == LI_TOOL_TYPE_PEN || pen.toolType == LI_TOOL_TYPE_ERASER) {
          tool = pen.toolType;
        }
        if (pen.eventType == LI_TOUCH_EVENT_BUTTON_ONLY) {
          buttons = pen.penButtons;
          return;
        }
        if (pen.eventType == LI_TOUCH_EVENT_HOVER_LEAVE || pen.eventType == LI_TOUCH_EVENT_CANCEL || pen.eventType == LI_TOUCH_EVENT_CANCEL_ALL) {
          in_range = false;
          tip = false;
          pressure = 0.0f;
          buttons = 0;
          return;
        }

        in_range = true;
        x = std::clamp(px, 0.0f, 1.0f);
        y = std::clamp(py, 0.0f, 1.0f);
        buttons = pen.penButtons;
        float pod = pen.pressureOrDistance;

        if (pen.eventType == LI_TOUCH_EVENT_DOWN || (pen.eventType == LI_TOUCH_EVENT_MOVE && tip)) {
          // Pressure 0 means "unknown": keep the last one while moving, a light touch on first contact
          if (pod > 0.0f) {
            pressure = std::clamp(pod, 0.0f, 1.0f);
          } else if (pen.eventType == LI_TOUCH_EVENT_DOWN) {
            pressure = 0.01f;
          }
          tip = true;
          distance = 0.0f;
        } else if (pen.eventType == LI_TOUCH_EVENT_UP) {
          tip = false;
          pressure = 0.0f;
          distance = 0.05f;
        } else {
          // Hover (or a move that never touched): distance 0 means "unknown"
          tip = false;
          pressure = 0.0f;
          distance = pod > 0.0f ? std::clamp(pod, 0.0f, 1.0f) : 0.3f;
        }

        if (pen.tilt != LI_TILT_UNKNOWN && pen.rotation != LI_ROT_UNKNOWN) {
          // Same polar -> X/Y conversion as the Windows Ink path in pen_update()
          double r = pen.rotation * M_PI / 180.0;
          double t = pen.tilt * M_PI / 180.0;
          tilt_x = (int) std::lround(std::atan2(std::sin(-r) * std::sin(t), std::cos(t)) * 180.0 / M_PI);
          tilt_y = (int) std::lround(std::atan2(std::cos(-r) * std::sin(t), std::cos(t)) * 180.0 / M_PI);
        } else if (pen.tilt == LI_TILT_UNKNOWN) {
          tilt_x = tilt_y = 0;
        }
      }

      // ---------------------------------------------------------- Intuos Pro M
      /// Tip, 3 side switches, eraser, invert, in range (+ sense, report 30 only)
      uint8_t ipm_flags() const {
        uint8_t f = 0;
        if (in_range) {
          f |= 0x40;  // in range
          if (tool == LI_TOOL_TYPE_ERASER) {
            f |= 0x20;  // invert
            if (tip) {
              f |= 0x10;  // eraser contact
            }
          } else if (tip) {
            f |= 0x01;  // tip
          }
          if (buttons & LI_PEN_BUTTON_PRIMARY) {
            f |= 0x02;
          }
          if (buttons & LI_PEN_BUTTON_SECONDARY) {
            f |= 0x04;
          }
          if (buttons & PEN_BUTTON_TERTIARY) {
            f |= 0x08;
          }
        }
        return f;
      }

      /// Native report 30 (after the driver sets DataMode 2), 34 bytes. The sense bit stays set and
      /// the pen's identity stays in the report when it leaves: without them Wacom_Tablet.exe
      /// crashed or ignored the tablet afterwards. Scan time: real time in 100 us units.
      std::vector<uint8_t> report30(uint16_t scan_time, uint16_t seq) const {
        std::vector<uint8_t> r;
        put8(r, 0x1E);
        put8(r, in_range ? 1 : 0);  // contact count
        put8(r, ipm_flags() | 0x80);  // + sense
        put24le(r, (uint32_t) (IPM_MARGIN + x * (IPM_X_MAX - 2 * IPM_MARGIN)));
        put24le(r, (uint32_t) (IPM_MARGIN + y * (IPM_Y_MAX - 2 * IPM_MARGIN)));
        put16le(r, tip ? (uint16_t) (pressure * IPM_P_MAX) : 0);
        put16le(r, (uint16_t) (int16_t) std::clamp(tilt_x, -90, 90));
        put16le(r, (uint16_t) (int16_t) std::clamp(tilt_y, -90, 90));
        put16le(r, 0);  // twist
        put16le(r, 0);
        put8(r, tip ? 0 : in_range ? (uint8_t) (distance * IPM_DIST_MAX) : IPM_DIST_MAX);
        put32le(r, PEN_SERIAL_LO);
        put32le(r, PEN_SERIAL_HI);
        put16le(r, tool == LI_TOOL_TYPE_ERASER ? TOOL_PRO_PEN2_ERASER : TOOL_PRO_PEN2);
        put16le(r, scan_time);
        put16le(r, seq);
        return r;
      }

      /// Generic HID pen report 6 (before the driver switches modes), 18 bytes
      std::vector<uint8_t> report06_ipm(uint16_t scan_time, uint16_t seq) const {
        std::vector<uint8_t> r;
        put8(r, 0x06);
        put8(r, in_range ? 1 : 0);
        put8(r, ipm_flags() & 0x7F);
        put16le(r, (uint16_t) (x * IPM_X_MAX_GENERIC));
        put16le(r, (uint16_t) (y * IPM_Y_MAX_GENERIC));
        put16le(r, tip ? (uint16_t) (pressure * IPM_P_MAX_GENERIC) : 0);
        put16le(r, (uint16_t) (int16_t) std::clamp(tilt_x * 100, -9000, 9000));
        put16le(r, (uint16_t) (int16_t) std::clamp(tilt_y * 100, -9000, 9000));
        put8(r, tip ? 0 : in_range ? (uint8_t) (distance * IPM_DIST_MAX) : IPM_DIST_MAX);
        put16le(r, scan_time);
        put16le(r, seq);
        return r;
      }

      // ---------------------------------------------------------- Huion Inspiroy H640P
      /**
       * Huion's report 0x08, 12 bytes: 0x80 | tip, barrel 1 (0x02), barrel 2 (0x04); X and Y in
       * 24 bits, their high bytes after the pressure; tilt, Y flipped. It has no in-range bit:
       * the pen leaving is the reports stopping (none out of range). The pen has no eraser.
       */
      std::vector<uint8_t> huion_report08() const {
        if (!in_range) {
          return {};
        }
        uint32_t hx = (uint32_t) (x * HUION_X_MAX), hy = (uint32_t) (y * HUION_Y_MAX);
        uint8_t f = 0x80;
        // This pen has no eraser: the eraser end of the client's pen only hovers (as a tip it drew)
        bool touching = tip && tool != LI_TOOL_TYPE_ERASER;
        if (touching) {
          f |= 0x01;
        }
        if (buttons & LI_PEN_BUTTON_PRIMARY) {
          f |= 0x02;
        }
        if (buttons & LI_PEN_BUTTON_SECONDARY) {
          f |= 0x04;
        }
        std::vector<uint8_t> r;
        put8(r, 0x08);
        put8(r, f);
        put16le(r, (uint16_t) hx);
        put16le(r, (uint16_t) hy);
        put16le(r, touching ? (uint16_t) (pressure * HUION_P_MAX) : 0);
        put8(r, (uint8_t) (hx >> 16));
        put8(r, (uint8_t) (hy >> 16));
        put8(r, 0);  // tilt X, Y: none
        put8(r, 0);
        return r;
      }

      /// The standard HID pen report 0x0A (Windows' own pen, before the Huion driver takes over)
      std::vector<uint8_t> huion_report0a() const {
        uint8_t f = 0;
        if (in_range) {
          f |= 0x40;  // in range
          if (tool == LI_TOOL_TYPE_ERASER) {
            f |= 0x08;  // invert
            if (tip) {
              f |= 0x04;  // eraser
            }
          } else if (tip) {
            f |= 0x01;  // tip
          }
          if (buttons & LI_PEN_BUTTON_PRIMARY) {
            f |= 0x02;  // barrel
          }
          if (buttons & LI_PEN_BUTTON_SECONDARY) {
            f |= 0x10;  // secondary tip: Huion's second button
          }
        }
        std::vector<uint8_t> r;
        put8(r, 0x0A);
        put8(r, f);
        put16le(r, (uint16_t) (x * HUION_X_MAX_GENERIC));
        put16le(r, (uint16_t) (y * HUION_Y_MAX_GENERIC));
        put16le(r, tip ? (uint16_t) (pressure * HUION_P_MAX) : 0);
        return r;
      }
    };

    // ---------------------------------------------------------------- shared state
    struct urb_t {
      uint32_t seqnum;
      uint32_t devid;
      uint32_t buflen;
    };

    struct session_t {
      SOCKET sock = INVALID_SOCKET;
      std::mutex send_mutex;
      std::deque<urb_t> pending_in;  // interrupt-IN URBs waiting for a report (guarded by g_mutex)
      std::deque<urb_t> pending_ep2;  // the Huion's pen interface (endpoint 2), until its driver takes over
      std::deque<urb_t> pending_other;  // IN URBs on other endpoints: never completed, until unlinked
      bool alive = true;  // guarded by g_mutex
    };

    std::mutex g_mutex;
    std::condition_variable g_cv;
    pen_state_t g_pen;
    std::deque<std::vector<uint8_t>> g_reports;
    std::shared_ptr<session_t> g_session;
    uint8_t g_data_mode = 1;
    std::map<uint8_t, std::vector<uint8_t>> g_features;
    // The model plugged in: chosen from pen_virtual_tablet_model ("auto": the Wacom driver's
    // Intuos Pro M, or a Huion Inspiroy H640P on a PC with the Huion driver) each time it is plugged in
    enum class model_e {
      intuos,
      huion
    };
    bool g_intuos = true;  ///< Intuos Pro M
    bool g_huion = false;  ///< Huion Inspiroy H640P
    bool g_huion_mode = false;  ///< The Huion driver read string 200: Huion's reports on endpoint 1
    std::atomic<model_e> g_wanted_model {model_e::intuos};  ///< What available() last found
    uint16_t g_report_seq = 0;
    std::thread g_battery_thread;
    std::chrono::steady_clock::time_point g_last_delivery {};  ///< The last report Windows took (guarded by g_mutex)
    std::atomic<bool> g_ready {false};  ///< Windows is taking the tablet's reports (see ready())
    HANDLE g_ready_event = nullptr;  ///< The same, for the extra screens' processes

    /**
     * Whether Windows has the tablet plugged in and is asking it for reports, kept in g_ready
     * and in a named event the extra screens' processes read (caller holds g_mutex). While it
     * isn't (the first seconds of a stream, a failed attach, the tablet gone), pen input goes
     * through Windows Ink instead of being lost.
     */
    void update_ready_locked() {
      bool reading = false;
      if (g_session && g_session->alive) {
        auto &pending = g_huion && !g_huion_mode ? g_session->pending_ep2 : g_session->pending_in;
        reading = !pending.empty() || std::chrono::steady_clock::now() - g_last_delivery < std::chrono::seconds(1);
      }
      if (reading != g_ready.exchange(reading)) {
        if (g_ready_event) {
          reading ? SetEvent(g_ready_event) : ResetEvent(g_ready_event);
        }
        BOOST_LOG(info) << "Virtual tablet: "sv << (reading ? "Windows is reading it: pen input goes to the tablet"sv : "not read by Windows: pen input goes through Windows Ink"sv);
      }
    }

    std::wstring ready_event_name() {
      return L"Local\\ApolloTabletReady-" + std::to_wstring(config::input.pen_virtual_tablet_port);
    }

    void set_model_locked(model_e m) {
      g_intuos = m == model_e::intuos;
      g_huion = m == model_e::huion;
    }

    // The model's descriptors
    struct model_t {
      const uint8_t *device;
      size_t device_size;
      const uint8_t *config;
      size_t config_size;
      const uint8_t *manufacturer;
      size_t manufacturer_size;
      const uint8_t *product;
      size_t product_size;
      const char *serial;
      const char *name;
    };

    model_t model() {
      if (g_huion) {
        namespace d = descriptors_huion;
        return {d::device, sizeof(d::device), d::config, sizeof(d::config), nullptr, 0, d::string_product,
                sizeof(d::string_product), "", "Huion Inspiroy H640P"};
      }
      namespace d = descriptors_intuos;
      return {d::device, sizeof(d::device), d::config, sizeof(d::config), d::string_manufacturer, sizeof(d::string_manufacturer),
              d::string_product, sizeof(d::string_product), IPM_SERIAL, "Wacom Intuos Pro M"};
    }

    /// The HID report descriptor of an interface (nullptr: none)
    const uint8_t *hid_report_descriptor(uint16_t iface, size_t &size) {
      if (g_huion) {
        if (iface > 1) {
          return nullptr;
        }
        size = iface == 0 ? sizeof(descriptors_huion::hid_report_if0) : sizeof(descriptors_huion::hid_report_if1);
        return iface == 0 ? descriptors_huion::hid_report_if0 : descriptors_huion::hid_report_if1;
      }
      if (iface == 0) {
        size = sizeof(descriptors_intuos::hid_report_if0);
        return descriptors_intuos::hid_report_if0;
      }
      if (iface == 2) {
        size = sizeof(descriptors_intuos::hid_report_if2);
        return descriptors_intuos::hid_report_if2;
      }
      return nullptr;
    }

    std::atomic<bool> g_running {false};
    std::atomic<bool> g_stopping {false};
    SOCKET g_listen = INVALID_SOCKET;
    SOCKET g_udp = INVALID_SOCKET;
    std::thread g_accept_thread;
    std::thread g_udp_thread;

    std::vector<uint8_t> string_descriptor(const std::string &ascii) {
      std::vector<uint8_t> d {(uint8_t) (2 + ascii.size() * 2), 0x03};
      for (char c : ascii) {
        put16le(d, (uint8_t) c);
      }
      return d;
    }

    void reset_features() {
      g_huion_mode = false;
      if (g_huion) {
        g_features.clear();  // the Huion has no feature reports
        g_data_mode = 1;
        return;
      }
      const char *serial = model().serial;
      std::vector<uint8_t> serial_report {0x14};
      for (size_t i = 0; i < 13; i++) {
        serial_report.push_back(i < std::strlen(serial) ? serial[i] : 0);
      }
      // The Wacom driver's reads, answered as a real Wacom does (captured from a Cintiq 22)
      g_features = {
        {0x02, {0x02, 0x01}},
        {0x03, {0x03, 0x00}},
        {0x04, {0x04, 0x00}},
        {0x07, {0x07, 0x02, 0x00, 0x04, 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {0x0C, {0x0C, 0x90, 0x01, 0x90, 0x01, 0x90, 0x01, 0x90, 0x01}},
        {0x14, serial_report},
      };
      g_data_mode = 1;
    }

    /// Queue the current pen state as an interrupt report (caller holds g_mutex)
    // Pen statistics, logged every 2 s while the pen is active ("Virtual tablet: pen ..."):
    // how often and how evenly pen events arrive from the client, and how often the host fell
    // behind (merged). Guarded by g_mutex.
    struct {
      std::chrono::steady_clock::time_point window_start {};
      std::chrono::steady_clock::time_point last_event {};
      int64_t max_gap_ms = 0;
      uint32_t events = 0, merged = 0, delivered = 0;
      float last_x = 0, last_y = 0;  // the latest position sent to the tablet (0..1)
      // What the client's pen gave: touching events, their pressure, buttons and tools seen
      uint32_t contact = 0, contact_no_pressure = 0;
      float min_pressure = 1.0f, max_pressure = 0.0f;
      uint8_t buttons = 0;
      bool eraser = false;
    } g_stats;

    void count_event_locked() {
      auto now = std::chrono::steady_clock::now();
      if (g_stats.last_event.time_since_epoch().count() != 0) {
        auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_stats.last_event).count();
        if (gap < 500) {
          g_stats.max_gap_ms = std::max<int64_t>(g_stats.max_gap_ms, gap);
        }
      }
      g_stats.last_event = now;
      g_stats.events++;
      if (g_stats.window_start.time_since_epoch().count() == 0) {
        g_stats.window_start = now;
        return;
      }

      auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_stats.window_start).count();
      if (elapsed >= 2000) {
        BOOST_LOG(info) << "Virtual tablet: pen "sv << g_stats.events * 1000 / elapsed << " events/s, max gap "sv
                        << g_stats.max_gap_ms << " ms, "sv << g_stats.delivered * 1000 / elapsed << " reports/s to the driver, "sv
                        << g_stats.merged << " merged (host behind)"sv;
        char pen_seen[200];
        if (g_stats.contact > 0) {
          snprintf(pen_seen, sizeof(pen_seen), "%u touching (%u without pressure), pressure %.2f..%.2f", g_stats.contact,
                   g_stats.contact_no_pressure, g_stats.contact > g_stats.contact_no_pressure ? g_stats.min_pressure : 0.0f,
                   g_stats.max_pressure);
        } else {
          snprintf(pen_seen, sizeof(pen_seen), "not touching");
        }
        BOOST_LOG(info) << "Virtual tablet: pen "sv << pen_seen << ", buttons "sv << (g_stats.buttons & LI_PEN_BUTTON_PRIMARY ? "1 "sv : ""sv)
                        << (g_stats.buttons & LI_PEN_BUTTON_SECONDARY ? "2 "sv : ""sv) << (g_stats.buttons & PEN_BUTTON_TERTIARY ? "3 "sv : ""sv)
                        << (g_stats.buttons ? ""sv : "none "sv) << (g_stats.eraser ? "+ eraser"sv : ""sv);

        // (No cursor position here: the cursor doesn't follow a hovering pen reliably, so it
        // read as a mapping error when there was none)
        g_stats = {};
      }
    }

    /// The Intuos reports' scan time: real time in 100 us units
    uint16_t scan_time_now() {
      auto now = std::chrono::steady_clock::now().time_since_epoch();
      return (uint16_t) (std::chrono::duration_cast<std::chrono::microseconds>(now).count() / 100);
    }

    /// The pen report for the mode the Wacom driver put the tablet in (caller holds g_mutex)
    std::vector<uint8_t> current_report_locked() {
      if (g_huion) {
        return g_huion_mode ? g_pen.huion_report08() : g_pen.huion_report0a();
      }
      g_report_seq++;
      return g_data_mode == 2 ? g_pen.report30(scan_time_now(), g_report_seq) : g_pen.report06_ipm(scan_time_now(), g_report_seq);
    }

    /**
     * An Intuos Pro reports its pad (ExpressKeys, dial buttons, dials) and its battery: the
     * Wacom driver builds its pad state from them, and without it Wacom_Tablet.exe crashed (null
     * object) when the pointer switched between the pen and the mouse. "Nothing pressed, battery
     * full", whenever the driver (re)initializes the tablet. Caller holds g_mutex.
     */
    void queue_pad_state_locked() {
      g_reports.push_back({0x11, 0, 0, 0, 0, 0, 0, 0, 0});  // report 17: pad idle
      g_reports.push_back({0x13, 100 | 0x80, 0, 0, 0, 0, 0, 0, 0});  // report 19: 100 %, powered
      g_cv.notify_all();
    }

    void queue_report_locked() {
      auto report = current_report_locked();
      if (report.empty()) {
        return;  // the Huion's pen out of range: its reports just stop
      }

      // If the host really fell behind (a backlog, not just a burst), the newest position is all
      // that matters: replace a queued report that differs only in motion (same report ID and
      // tip/button/eraser/range flags) instead of lining up stale positions. Presses, releases
      // and button changes always get their own report, so nothing is lost.
      size_t key = g_intuos ? 3 : 2;  // report ID (+ contact count) + flags
      if (g_reports.size() >= MOTION_BACKLOG) {
        auto &last = g_reports.back();
        if (last.size() == report.size() && last.size() >= key && std::equal(last.begin(), last.begin() + key, report.begin())) {
          last = std::move(report);
          g_stats.merged++;
          g_cv.notify_all();
          return;
        }
      }

      g_reports.push_back(std::move(report));
      while (g_reports.size() > MAX_QUEUED_REPORTS) {
        g_reports.pop_front();  // keep latency bounded
      }
      g_cv.notify_all();
    }

    // ---------------------------------------------------------------- control endpoint
    /// Returns the URB status (0, or EPIPE_STATUS for a STALL) and fills `in` for IN transfers
    int32_t control(const uint8_t *setup, const std::vector<uint8_t> &out, std::vector<uint8_t> &in) {
      uint8_t bm_request_type = setup[0], b_request = setup[1];
      uint16_t w_value = get16le(setup + 2), w_index = get16le(setup + 4), w_length = get16le(setup + 6);
      auto m = model();
      int type = (bm_request_type >> 5) & 3;

      auto reply = [&](const uint8_t *data, size_t size) {
        in.assign(data, data + std::min<size_t>(size, w_length));
        return 0;
      };

      if (type == 0) {  // standard
        switch (b_request) {
          case 6:  // GET_DESCRIPTOR
            {
              uint8_t dtype = w_value >> 8, index = w_value & 0xFF;
              if (dtype == 0x01) {
                return reply(m.device, m.device_size);
              }
              if (dtype == 0x02) {
                return reply(m.config, m.config_size);
              }
              if (dtype == 0x22) {
                size_t size = 0;
                auto report = hid_report_descriptor(w_index, size);
                return report ? reply(report, size) : EPIPE_STATUS;
              }
              if (dtype == 0x21) {
                // The 9-byte HID descriptor of interface w_index, inside the configuration descriptor
                int iface = -1;
                for (size_t i = 0; i + 1 < m.config_size && m.config[i] != 0; i += m.config[i]) {
                  if (m.config[i + 1] == 0x04) {
                    iface = m.config[i + 2];
                  } else if (m.config[i + 1] == 0x21 && iface == w_index) {
                    return reply(m.config + i, m.config[i]);
                  }
                }
                return EPIPE_STATUS;
              }
              if (dtype == 0x03) {
                static const uint8_t langids[] = {0x04, 0x03, 0x09, 0x04};
                if (index == 0) {
                  return reply(langids, sizeof(langids));
                }
                if (g_huion) {
                  namespace d = descriptors_huion;
                  switch (index) {
                    case 6:
                      return reply(d::string_product, sizeof(d::string_product));
                    case 123:
                      return reply(d::string_123, sizeof(d::string_123));
                    case 200:
                      {
                        // The Huion driver reads its parameters: from now on the real tablet
                        // sends Huion's own reports on interface 0
                        std::lock_guard lg(g_mutex);
                        if (!g_huion_mode) {
                          g_huion_mode = true;
                          g_reports.clear();
                          g_cv.notify_all();
                          BOOST_LOG(info) << "Virtual tablet: the Huion driver took over the tablet"sv;
                        }
                        return reply(d::string_params, sizeof(d::string_params));
                      }
                    case 201:
                      return reply(d::string_firmware, sizeof(d::string_firmware));
                    case 202:
                      return reply(d::string_maker, sizeof(d::string_maker));
                    default:
                      return EPIPE_STATUS;  // as the real one, which has no manufacturer string
                  }
                }
                if (index == 1) {
                  return reply(m.manufacturer, m.manufacturer_size);
                }
                if (index == 2) {
                  return reply(m.product, m.product_size);
                }
                if (index == 3) {
                  auto s = string_descriptor(m.serial);
                  return reply(s.data(), s.size());
                }
              }
              return EPIPE_STATUS;  // qualifier, BOS, MS OS descriptors: a full-speed device has none
            }
          case 0:  // GET_STATUS: self-powered, as captured (the Huion: bus powered)
            {
              static const uint8_t status[] = {0x01, 0x00}, bus_powered[] = {0x00, 0x00};
              return g_huion ? reply(bus_powered, sizeof(bus_powered)) : reply(status, sizeof(status));
            }
          case 8:  // GET_CONFIGURATION
            {
              static const uint8_t cfg[] = {0x01};
              return reply(cfg, sizeof(cfg));
            }
          case 10:  // GET_INTERFACE
            {
              static const uint8_t alt[] = {0x00};
              return reply(alt, sizeof(alt));
            }
          case 1:  // CLEAR_FEATURE
          case 3:  // SET_FEATURE
          case 9:  // SET_CONFIGURATION
          case 11:  // SET_INTERFACE
            return 0;
          default:
            return EPIPE_STATUS;
        }
      }

      if (type == 1) {  // HID class
        uint8_t report_type = w_value >> 8, report_id = w_value & 0xFF;
        if (w_index != 0) {
          // The Intuos Pro's second HID interface: nothing to report
          return (b_request == 0x0A || b_request == 0x0B || b_request == 0x09) ? 0 : EPIPE_STATUS;
        }
        switch (b_request) {
          case 0x0A:  // SET_IDLE
          case 0x0B:  // SET_PROTOCOL
            return 0;
          case 0x02:  // GET_IDLE
            {
              static const uint8_t idle[] = {0x00};
              return reply(idle, sizeof(idle));
            }
          case 0x03:  // GET_PROTOCOL
            {
              static const uint8_t proto[] = {0x01};
              return reply(proto, sizeof(proto));
            }
          case 0x09:  // SET_REPORT
            {
              if (report_type != 3) {
                return 0;
              }
              if (report_id == 0x83) {
                return EPIPE_STATUS;  // the inbox pen stack's probe; the real tablet stalls it
              }
              if (g_huion) {
                return 0;
              }
              std::lock_guard lg(g_mutex);
              if (report_id == 0x02 && out.size() >= 2) {
                if (g_data_mode != out[1]) {
                  BOOST_LOG(info) << "Virtual tablet: Wacom driver set data mode "sv << (int) out[1];
                }
                g_data_mode = out[1];
                g_features[0x02] = {0x02, g_data_mode};
                if (g_intuos && g_data_mode == 2) {
                  queue_pad_state_locked();
                }
              } else {
                if (g_features.find(report_id) == g_features.end()) {
                  g_features[report_id] = out;
                }
                if (report_id == 0x04 && g_intuos) {
                  queue_pad_state_locked();  // a (re)starting driver sets 0x04 first
                }
              }
              return 0;
            }
          case 0x01:  // GET_REPORT
            {
              std::lock_guard lg(g_mutex);
              if (report_type == 3) {
                auto it = g_features.find(report_id);
                if (it == g_features.end()) {
                  return EPIPE_STATUS;
                }
                in.assign(it->second.begin(), it->second.begin() + std::min<size_t>(it->second.size(), w_length));
                return 0;
              }
              if (report_type == 1) {
                std::vector<uint8_t> r;
                if (g_huion) {
                  r = report_id == 0x08 ? g_pen.huion_report08() : std::vector<uint8_t> {};
                } else if (report_id == 0x1E) {
                  r = g_pen.report30(scan_time_now(), g_report_seq);
                } else if (report_id == 0x06) {
                  r = g_pen.report06_ipm(scan_time_now(), g_report_seq);
                }
                if (r.empty()) {
                  return EPIPE_STATUS;
                }
                in.assign(r.begin(), r.begin() + std::min<size_t>(r.size(), w_length));
                return 0;
              }
              return EPIPE_STATUS;
            }
          default:
            return EPIPE_STATUS;
        }
      }

      return EPIPE_STATUS;  // vendor requests
    }

    // ---------------------------------------------------------------- USB/IP session
    std::vector<uint8_t> usb_device_record() {
      auto m = model();
      const uint8_t *dev = m.device;
      std::vector<uint8_t> v;
      std::string path = "/sys/devices/pci0000:00/0000:00:1d.0/usb1/1-1";
      v.insert(v.end(), path.begin(), path.end());
      v.resize(256, 0);
      std::string busid = BUSID;
      v.insert(v.end(), busid.begin(), busid.end());
      v.resize(256 + 32, 0);
      put32be(v, 1);  // busnum
      put32be(v, 1);  // devnum
      put32be(v, 2);  // full speed
      put16be(v, get16le(dev + 8));  // idVendor
      put16be(v, get16le(dev + 10));  // idProduct
      put16be(v, get16le(dev + 12));  // bcdDevice
      put8(v, dev[4]);
      put8(v, dev[5]);
      put8(v, dev[6]);
      put8(v, 1);  // bConfigurationValue
      put8(v, dev[17]);  // bNumConfigurations
      put8(v, m.config[4]);  // bNumInterfaces
      return v;
    }

    void send_ret_submit(session_t &s, uint32_t seqnum, uint32_t devid, uint32_t direction, uint32_t ep, int32_t status, const std::vector<uint8_t> &data, int64_t actual = -1) {
      std::vector<uint8_t> v;
      put32be(v, RET_SUBMIT);
      put32be(v, seqnum);
      put32be(v, devid);
      put32be(v, direction);
      put32be(v, ep);
      put32be(v, (uint32_t) status);
      put32be(v, (uint32_t) (actual >= 0 ? actual : (int64_t) data.size()));
      put32be(v, 0);
      put32be(v, 0);
      put32be(v, 0);
      v.resize(48, 0);
      v.insert(v.end(), data.begin(), data.end());
      std::lock_guard lg(s.send_mutex);
      send_all(s.sock, v);
    }

    void report_pump(std::shared_ptr<session_t> s) {
      // The Huion's standard pen reports go on endpoint 2 until its driver takes over
      auto pending = [&]() -> std::deque<urb_t> & {
        return g_huion && !g_huion_mode ? s->pending_ep2 : s->pending_in;
      };
      std::vector<uint8_t> last_sent;
      auto last_sent_at = std::chrono::steady_clock::now();
      while (true) {
        urb_t urb;
        uint32_t ep;
        size_t key;
        std::vector<uint8_t> report;
        {
          std::unique_lock lk(g_mutex);
          bool ready = g_cv.wait_for(lk, 15ms, [&] {
            return !s->alive || (!pending().empty() && !g_reports.empty());
          });
          if (!s->alive) {
            return;
          }
          if (!ready) {
            // A real Huion keeps reporting while the pen is in range, and its driver takes a pause
            // as the pen leaving: repeat the pen's state while nothing new comes
            if (!g_huion || !g_huion_mode || !g_pen.in_range || pending().empty()) {
              continue;
            }
            report = current_report_locked();
          } else {
            report = std::move(g_reports.front());
            g_reports.pop_front();
          }
          ep = &pending() == &s->pending_ep2 ? 2 : 1;
          urb = pending().front();
          pending().pop_front();
          g_stats.delivered++;
          g_last_delivery = std::chrono::steady_clock::now();
          key = g_intuos ? 3 : 2;
        }
        // Motion that arrived in a burst goes out a little apart, as a tablet reports it
        if (report.size() == last_sent.size() && report.size() >= key && std::equal(report.begin(), report.begin() + key, last_sent.begin())) {
          std::this_thread::sleep_until(last_sent_at + MOTION_SPACING);
        }
        last_sent = report;
        last_sent_at = std::chrono::steady_clock::now();
        if (report.size() > urb.buflen) {
          report.resize(urb.buflen);
        }
        send_ret_submit(*s, urb.seqnum, urb.devid, DIR_IN, ep, 0, report);
      }
    }

    void run_session(std::shared_ptr<session_t> s) {
      std::thread pump(report_pump, s);
      uint8_t hdr[48];
      while (recv_exact(s->sock, hdr, sizeof(hdr))) {
        uint32_t cmd = get32be(hdr), seqnum = get32be(hdr + 4), devid = get32be(hdr + 8);
        uint32_t direction = get32be(hdr + 12), ep = get32be(hdr + 16);

        if (cmd == CMD_SUBMIT) {
          uint32_t buflen = get32be(hdr + 24);
          std::vector<uint8_t> out;
          if (direction == DIR_OUT && buflen) {
            out.resize(buflen);
            if (!recv_exact(s->sock, out.data(), (int) buflen)) {
              break;
            }
          }
          if (ep == 0) {
            std::vector<uint8_t> in;
            int32_t status = control(hdr + 40, out, in);
            if (direction == DIR_IN && in.size() > buflen) {
              in.resize(buflen);
            }
            send_ret_submit(*s, seqnum, devid, direction, ep, status, direction == DIR_IN ? in : std::vector<uint8_t> {});
          } else if (ep == 1 && direction == DIR_IN) {
            std::lock_guard lg(g_mutex);
            s->pending_in.push_back({seqnum, devid, buflen});
            update_ready_locked();
            g_cv.notify_all();
          } else if (g_huion && ep == 2 && direction == DIR_IN) {
            std::lock_guard lg(g_mutex);
            s->pending_ep2.push_back({seqnum, devid, buflen});
            update_ready_locked();
            g_cv.notify_all();
          } else if (g_intuos && direction == DIR_IN) {
            // The Intuos Pro's second HID interface: nothing to report, the URB waits until unlinked
            std::lock_guard lg(g_mutex);
            s->pending_other.push_back({seqnum, devid, buflen});
          } else if (g_intuos && direction == DIR_OUT) {
            send_ret_submit(*s, seqnum, devid, direction, ep, 0, {}, (int64_t) out.size());  // vendor bulk OUT: accepted
          } else {
            send_ret_submit(*s, seqnum, devid, direction, ep, EPIPE_STATUS, {});
          }
        } else if (cmd == CMD_UNLINK) {
          uint32_t target = get32be(hdr + 20);
          int32_t status = 0;
          {
            std::lock_guard lg(g_mutex);
            for (auto *pending : {&s->pending_in, &s->pending_ep2, &s->pending_other}) {
              auto it = std::find_if(pending->begin(), pending->end(), [&](const urb_t &u) {
                return u.seqnum == target;
              });
              if (it != pending->end()) {
                pending->erase(it);
                status = ECONNRESET_STATUS;
              }
            }
          }
          std::vector<uint8_t> v;
          put32be(v, RET_UNLINK);
          put32be(v, seqnum);
          put32be(v, devid);
          put32be(v, direction);
          put32be(v, ep);
          put32be(v, (uint32_t) status);
          v.resize(48, 0);
          std::lock_guard lg(s->send_mutex);
          send_all(s->sock, v);
        } else {
          break;
        }
      }

      {
        std::lock_guard lg(g_mutex);
        s->alive = false;
        update_ready_locked();
        g_cv.notify_all();
      }
      pump.join();
      ::closesocket(s->sock);
      BOOST_LOG(info) << "Virtual tablet: detached"sv;
    }

    void handle_client(SOCKET c) {
      uint8_t hdr[8];
      if (!recv_exact(c, hdr, sizeof(hdr))) {
        ::closesocket(c);
        return;
      }
      uint16_t code = (hdr[2] << 8) | hdr[3];

      if (code == OP_REQ_DEVLIST) {
        std::vector<uint8_t> v;
        put16be(v, USBIP_VERSION);
        put16be(v, OP_REP_DEVLIST);
        put32be(v, ST_OK);
        put32be(v, 1);
        auto dev = usb_device_record();
        v.insert(v.end(), dev.begin(), dev.end());
        // Interfaces: class/subclass/protocol of each interface descriptor inside the config
        auto m = model();
        for (size_t i = 0; i + 1 < m.config_size && m.config[i] != 0; i += m.config[i]) {
          if (m.config[i + 1] == 0x04) {
            put8(v, m.config[i + 5]);
            put8(v, m.config[i + 6]);
            put8(v, m.config[i + 7]);
            put8(v, 0);
          }
        }
        send_all(c, v);
        ::closesocket(c);
        return;
      }

      if (code == OP_REQ_IMPORT) {
        uint8_t busid[32];
        if (!recv_exact(c, busid, sizeof(busid))) {
          ::closesocket(c);
          return;
        }
        std::vector<uint8_t> v;
        put16be(v, USBIP_VERSION);
        put16be(v, OP_REP_IMPORT);
        if (std::strncmp((const char *) busid, BUSID, sizeof(busid)) != 0) {
          put32be(v, ST_NODEV);
          send_all(c, v);
          ::closesocket(c);
          return;
        }
        put32be(v, ST_OK);
        auto dev = usb_device_record();
        v.insert(v.end(), dev.begin(), dev.end());

        auto s = std::make_shared<session_t>();
        s->sock = c;
        {
          std::lock_guard lg(g_mutex);
          // One tablet, one attachment: a new import replaces a stale one
          if (g_session && g_session->alive) {
            ::shutdown(g_session->sock, SD_BOTH);
          }
          g_session = s;
          g_reports.clear();
          reset_features();
        }
        BOOST_LOG(info) << "Virtual tablet: attached ("sv << model().name << ", serial "sv << model().serial << ')';
        if (send_all(c, v)) {
          run_session(s);
        } else {
          ::closesocket(c);
        }
        return;
      }

      ::closesocket(c);
    }

    void accept_loop() {
      while (!g_stopping) {
        SOCKET c = ::accept(g_listen, nullptr, nullptr);
        if (c == INVALID_SOCKET) {
          if (g_stopping) {
            break;
          }
          std::this_thread::sleep_for(100ms);
          continue;
        }
        BOOL nodelay = TRUE;
        ::setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (const char *) &nodelay, sizeof(nodelay));
        std::thread(handle_client, c).detach();
      }
    }

    // ---------------------------------------------------------------- pen events from other instances
    void udp_loop() {
      char buf[256];
      while (!g_stopping) {
        int n = ::recvfrom(g_udp, buf, sizeof(buf), 0, nullptr, nullptr);
        if (n < 24) {
          if (n == SOCKET_ERROR && g_stopping) {
            break;
          }
          continue;
        }
        if (std::memcmp(buf, "VWP1", 4) != 0) {
          continue;
        }
        // Only our own extra screens: the packet ends with the token they got from us. Without
        // it any program on this PC could move and click the pen, on the sign-in and UAC screens too.
        const auto &token = pen_token();
        if (n < 24 + (int) token.size() || std::memcmp(buf + 24, token.data(), token.size()) != 0) {
          static bool logged = false;
          if (!logged) {
            logged = true;
            BOOST_LOG(warning) << "Virtual tablet: ignoring pen events from a program that isn't one of our extra screens"sv;
          }
          continue;
        }
        pen_input_t pen {};
        float x, y;
        pen.eventType = (uint8_t) buf[4];
        pen.toolType = (uint8_t) buf[5];
        pen.penButtons = (uint8_t) buf[6];
        std::memcpy(&x, buf + 8, 4);
        std::memcpy(&y, buf + 12, 4);
        std::memcpy(&pen.pressureOrDistance, buf + 16, 4);
        std::memcpy(&pen.rotation, buf + 20, 2);
        pen.tilt = (uint8_t) buf[22];
        submit(pen, x, y);
      }
    }

    // ---------------------------------------------------------------- plugging it in
    std::wstring usbip_exe() {
      wchar_t pf[MAX_PATH];
      DWORD n = GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
      std::wstring base = (n > 0 && n < MAX_PATH) ? std::wstring(pf) : L"C:\\Program Files";
      return base + L"\\USBip\\usbip.exe";
    }

    /// Run usbip.exe with arguments, capturing its output; returns false if it couldn't run
    bool run_usbip(const std::wstring &args, std::string &output, DWORD &exit_code) {
      auto exe = usbip_exe();
      if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
      }

      SECURITY_ATTRIBUTES sa {sizeof(sa), nullptr, TRUE};
      HANDLE read_end, write_end;
      if (!CreatePipe(&read_end, &write_end, &sa, 0)) {
        return false;
      }
      SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);

      STARTUPINFOW si {};
      si.cb = sizeof(si);
      si.dwFlags = STARTF_USESTDHANDLES;
      si.hStdOutput = write_end;
      si.hStdError = write_end;
      PROCESS_INFORMATION pi {};
      std::wstring cmd = L"\"" + exe + L"\" " + args;
      BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
      CloseHandle(write_end);
      if (!ok) {
        CloseHandle(read_end);
        return false;
      }

      // Its output until it ends, 30 s at most: a usbip.exe that hangs (it has, on a detach) is
      // ended, instead of keeping the tablet from being plugged in or out for good
      char buf[512];
      DWORD got, waiting;
      auto deadline = GetTickCount64() + 30000;
      bool ended = false;
      while (true) {
        while (PeekNamedPipe(read_end, nullptr, 0, nullptr, &waiting, nullptr) && waiting > 0 &&
               ReadFile(read_end, buf, sizeof(buf), &got, nullptr) && got > 0) {
          output.append(buf, got);
        }
        if (ended) {
          break;
        }
        ended = WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0;  // then once more for the rest
        if (!ended && GetTickCount64() > deadline) {
          BOOST_LOG(warning) << "Virtual tablet: usbip.exe didn't finish in 30 s, ending it"sv;
          TerminateProcess(pi.hProcess, 1);
          WaitForSingleObject(pi.hProcess, 2000);
          break;
        }
      }
      GetExitCodeProcess(pi.hProcess, &exit_code);
      CloseHandle(pi.hProcess);
      CloseHandle(pi.hThread);
      CloseHandle(read_end);
      return true;
    }

    // The tablet is plugged into Windows only while a Moonlight stream runs, so at the office
    // only the real tablet (or Parsec's) is there. One worker applies the latest wish.
    std::mutex g_plug_mutex;
    std::atomic<bool> g_want_plugged {false};

    /// usbip-win2's port number for our tablet ("Port 01: ..." above our usbip:// line), or -1
    int our_usbip_port(const std::string &port_output) {
      std::string ours = "usbip://127.0.0.1:" + std::to_string(USBIP_TCP_PORT) + "/" + BUSID;
      auto at = port_output.find(ours);
      if (at == std::string::npos) {
        return -1;
      }
      auto port = port_output.rfind("Port ", at);
      if (port == std::string::npos) {
        return -1;
      }
      return std::atoi(port_output.c_str() + port + 5);
    }

    /// The screens on the desktop: name, position and size of each
    std::wstring display_layout() {
      std::wstring layout;
      DISPLAY_DEVICEW adapter {};
      adapter.cb = sizeof(adapter);
      for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &adapter, 0); i++, adapter.cb = sizeof(adapter)) {
        if (!(adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) {
          continue;
        }
        DEVMODEW mode {};
        mode.dmSize = sizeof(mode);
        EnumDisplaySettingsExW(adapter.DeviceName, ENUM_CURRENT_SETTINGS, &mode, 0);
        layout += std::wstring(adapter.DeviceName) + L"@" + std::to_wstring(mode.dmPosition.x) + L"," +
                  std::to_wstring(mode.dmPosition.y) + L":" + std::to_wstring(mode.dmPelsWidth) + L"x" +
                  std::to_wstring(mode.dmPelsHeight) + L";";
      }
      return layout;
    }

    /**
     * The Wacom driver maps a pen display with the screen layout it sees when the tablet
     * appears. At a stream's start the screens are still being created and arranged, so wait
     * until the layout has been the same for 4 s (at most 20 s).
     */
    bool wait_for_stable_screens() {
      auto start = std::chrono::steady_clock::now();
      auto stable_since = start;
      auto layout = display_layout();
      while (std::chrono::steady_clock::now() - stable_since < 4s) {
        if (!g_want_plugged || g_stopping) {
          return false;
        }
        if (std::chrono::steady_clock::now() - start > 20s) {
          break;
        }
        std::this_thread::sleep_for(250ms);
        auto now_layout = display_layout();
        if (now_layout != layout) {
          layout = std::move(now_layout);
          stable_since = std::chrono::steady_clock::now();
        }
      }
      return true;
    }

    /**
     * The Huion driver: its install folder, or its core program running (it has no service of
     * its own to look for).
     */
    bool huion_driver_installed() {
      for (const wchar_t *var : {L"ProgramFiles", L"ProgramFiles(x86)"}) {
        wchar_t dir[MAX_PATH];
        DWORD n = GetEnvironmentVariableW(var, dir, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
          auto attributes = GetFileAttributesW((std::wstring(dir) + L"\\HuionTablet").c_str());
          if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
            return true;
          }
        }
      }
      bool found = false;
      HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
      if (snapshot != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W entry {};
        entry.dwSize = sizeof(entry);
        for (BOOL more = Process32FirstW(snapshot, &entry); more && !found; more = Process32NextW(snapshot, &entry)) {
          found = _wcsicmp(entry.szExeFile, L"HuionTabletCore.exe") == 0 || _wcsicmp(entry.szExeFile, L"TabletDriverCore.exe") == 0;
        }
        CloseHandle(snapshot);
      }
      return found;
    }

    const char *model_name(model_e m) {
      return m == model_e::huion ? "Huion Inspiroy H640P" : "Wacom Intuos Pro M";
    }

    void apply_plugged() {
      std::lock_guard lg(g_plug_mutex);
      bool want = g_want_plugged;
      if (g_stopping) {
        return;
      }
      if (want && !available()) {
        return;  // no tablet driver (or usbip-win2): pen input goes through Windows Ink
      }

      std::string out;
      DWORD code = 0;
      if (!run_usbip(L"port", out, code)) {
        BOOST_LOG(warning) << "Virtual tablet: usbip-win2 not found ("sv << "C:\\Program Files\\USBip\\usbip.exe"sv
                           << "); install it from https://github.com/vadimgrn/usbip-win2 so Windows can see the tablet"sv;
        return;
      }
      int port = our_usbip_port(out);

      if (want && port < 0) {
        if (!wait_for_stable_screens()) {
          return;  // the stream ended meanwhile
        }
        {
          // The model for this PC's driver, decided while unplugged
          std::lock_guard lg_state(g_mutex);
          model_e m = g_wanted_model;
          if ((m == model_e::huion) != g_huion || (m == model_e::intuos) != g_intuos) {
            set_model_locked(m);
            reset_features();
            BOOST_LOG(info) << "Virtual tablet: now a "sv << model_name(m);
          }
        }
        out.clear();
        auto args = L"-t " + std::to_wstring(USBIP_TCP_PORT) + L" attach -r 127.0.0.1 -b " + std::wstring(BUSID, BUSID + std::strlen(BUSID));
        run_usbip(args, out, code);
        if (code == 0) {
          BOOST_LOG(info) << "Virtual tablet: plugged in via usbip-win2"sv;
        } else {
          BOOST_LOG(warning) << "Virtual tablet: usbip attach failed ("sv << code << "): "sv << out;
        }
      } else if (!want && port >= 0) {
        out.clear();
        run_usbip(L"detach -p " + std::to_wstring(port), out, code);
        if (code == 0) {
          BOOST_LOG(info) << "Virtual tablet: unplugged (no stream)"sv;
        } else {
          BOOST_LOG(warning) << "Virtual tablet: usbip detach failed ("sv << code << "): "sv << out;
        }
      }
    }

    // ---------------------------------------------------------------- recovery after a driver crash
    //
    // When the tablet driver's program dies, the one that comes back may no longer see the tablet
    // (Wacom Center: "Connect a device"): the pen was dead until someone restarted the Wacom
    // service or the PC. While a stream wants the tablet, a watch every 2 s:
    // - the driver's program was replaced (it crashed and came back): the tablet is unplugged and
    //   plugged in again, so the new one finds it as at the start;
    // - the Wacom driver's program has been gone for 20 s although its service runs: the service
    //   is restarted (what one did by hand), then the above;
    // - the tablet's own connection is gone for 30 s: it is plugged in again.
    // Meanwhile pen input goes through Windows Ink (see ready()).

    std::atomic<int> g_watch_generation {0};

    /// The tablet driver's programs (Wacom's, or Huion's for the Huion model), sorted
    std::vector<DWORD> driver_pids(bool huion) {
      std::vector<DWORD> pids;
      HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
      if (snapshot == INVALID_HANDLE_VALUE) {
        return pids;
      }
      PROCESSENTRY32W entry {};
      entry.dwSize = sizeof(entry);
      for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        bool match = huion ? (_wcsicmp(entry.szExeFile, L"HuionTabletCore.exe") == 0 || _wcsicmp(entry.szExeFile, L"TabletDriverCore.exe") == 0) :
                             _wcsicmp(entry.szExeFile, L"Wacom_Tablet.exe") == 0;
        if (match) {
          pids.push_back(entry.th32ProcessID);
        }
      }
      CloseHandle(snapshot);
      std::sort(pids.begin(), pids.end());
      return pids;
    }

    /// Stop and start the Wacom service (we run as SYSTEM); true when it runs again
    bool restart_wacom_service() {
      bool ok = false;
      if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
        for (const wchar_t *name : {L"WTabletServicePro", L"WTabletServiceCon"}) {
          SC_HANDLE service = OpenServiceW(scm, name, SERVICE_STOP | SERVICE_START | SERVICE_QUERY_STATUS);
          if (!service) {
            continue;
          }
          SERVICE_STATUS status {};
          ControlService(service, SERVICE_CONTROL_STOP, &status);
          for (int i = 0; i < 60 && QueryServiceStatus(service, &status) && status.dwCurrentState != SERVICE_STOPPED; i++) {
            std::this_thread::sleep_for(250ms);
          }
          ok = StartServiceW(service, 0, nullptr) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
          CloseServiceHandle(service);
          break;
        }
        CloseServiceHandle(scm);
      }
      return ok;
    }

    /// Unplug the tablet and plug it in again (Windows and the driver see it arrive anew)
    void replug(const char *why) {
      BOOST_LOG(warning) << "Virtual tablet: "sv << why << ": unplugging it and plugging it in again"sv;
      {
        std::lock_guard lg(g_plug_mutex);
        std::string out;
        DWORD code = 0;
        if (run_usbip(L"port", out, code)) {
          int port = our_usbip_port(out);
          if (port >= 0) {
            out.clear();
            run_usbip(L"detach -p " + std::to_wstring(port), out, code);
          }
        }
      }
      std::this_thread::sleep_for(2s);
      apply_plugged();
    }

    void watch_driver(int generation) {
      using clock = std::chrono::steady_clock;
      const clock::time_point never {};
      std::vector<DWORD> known;  // the driver's programs while the tablet was plugged in
      bool known_valid = false;
      std::vector<DWORD> restarted;  // the ones that replaced them, settling
      clock::time_point restarted_since = never, missing_since = never, detached_since = never;
      clock::time_point service_restarted = never, last_attach = never;

      while (!g_stopping && g_watch_generation == generation) {
        std::this_thread::sleep_for(2s);
        if (g_stopping || g_watch_generation != generation) {
          break;
        }
        auto now = clock::now();
        if (!g_want_plugged || !available()) {  // (no driver or usbip-win2: Windows Ink anyway)
          known_valid = false;
          restarted.clear();
          restarted_since = missing_since = detached_since = never;
          continue;
        }

        bool attached, huion;
        {
          std::lock_guard lg(g_mutex);
          attached = g_session && g_session->alive;
          huion = g_huion;
        }

        // The tablet's connection is gone although a stream wants it (a stream's start takes up
        // to 25 s: the screens settle first)
        if (!attached) {
          known_valid = false;
          if (detached_since == never) {
            detached_since = now;
          } else if (now - detached_since > 30s && (last_attach == never || now - last_attach > 60s)) {
            last_attach = now;
            detached_since = never;
            BOOST_LOG(warning) << "Virtual tablet: not plugged in although a stream wants it: plugging it in again"sv;
            apply_plugged();
          }
          continue;
        }
        detached_since = never;

        auto pids = driver_pids(huion);
        if (!known_valid) {
          known = pids;
          known_valid = true;
          restarted.clear();
          restarted_since = missing_since = never;
          continue;
        }
        bool lost = std::any_of(known.begin(), known.end(), [&](DWORD pid) {
          return !std::binary_search(pids.begin(), pids.end(), pid);
        });
        if (!lost) {
          known = pids;  // only new ones (another user's session): nothing died
          missing_since = never;
          continue;
        }

        if (pids.empty()) {
          restarted.clear();
          restarted_since = never;
          if (missing_since == never) {
            missing_since = now;
            BOOST_LOG(warning) << "Virtual tablet: the tablet driver's program ended"sv;
          } else if (!huion && now - missing_since > 20s && (service_restarted == never || now - service_restarted > 5min)) {
            service_restarted = now;
            bool ok = restart_wacom_service();
            BOOST_LOG(warning) << "Virtual tablet: the Wacom driver's program has been gone for 20 s; "sv
                               << (ok ? "restarted the Wacom service"sv : "couldn't restart the Wacom service"sv);
          }
          continue;
        }
        missing_since = never;

        // Came back: once it has had a few seconds to start, the tablet arrives anew for it
        if (pids != restarted) {
          restarted = pids;
          restarted_since = now;
          continue;
        }
        if (now - restarted_since < 5s) {
          continue;
        }
        replug("the tablet driver's program restarted");
        known_valid = false;
        restarted.clear();
        restarted_since = never;
      }
    }
  }  // namespace

  /**
   * Looks for the tablet drivers and usbip-win2, and picks the model. Not on the pen's path: it
   * asks the service manager and lists the running processes (milliseconds, felt mid-stroke).
   * Also starts a Wacom service found stopped while a stream wants the tablet (its program had
   * crashed: the tablet stayed "not connected" until someone restarted the service by hand).
   */
  static bool refresh_available() {
    static std::mutex mutex;
    static bool wacom = false, huion = false, usbip = false, usable = false, logged = false;
    static std::chrono::steady_clock::time_point service_started {};
    std::lock_guard lg(mutex);

    bool had_wacom = wacom, had_huion = huion, had_usbip = usbip;
    wacom = false;
    if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
      for (const wchar_t *name : {L"WTabletServicePro", L"WTabletServiceCon"}) {
        if (SC_HANDLE service = OpenServiceW(scm, name, SERVICE_QUERY_STATUS)) {
          SERVICE_STATUS status {};
          bool stopped = QueryServiceStatus(service, &status) && status.dwCurrentState == SERVICE_STOPPED;
          CloseServiceHandle(service);
          wacom = true;
          auto now = std::chrono::steady_clock::now();
          if (stopped && g_running && g_want_plugged && now - service_started > 60s) {
            service_started = now;
            if (SC_HANDLE starter = OpenServiceW(scm, name, SERVICE_START)) {
              bool ok = StartServiceW(starter, 0, nullptr);
              BOOST_LOG(warning) << "Virtual tablet: the Wacom service was stopped; "sv << (ok ? "started it again"sv : "couldn't start it"sv);
              CloseServiceHandle(starter);
            }
          }
          break;
        }
      }
      CloseServiceHandle(scm);
    }
    huion = huion_driver_installed();
    usbip = GetFileAttributesW(usbip_exe().c_str()) != INVALID_FILE_ATTRIBUTES;

    // The model: as configured, or ("auto") the one this PC's tablet driver takes; the Wacom
    // driver wins if both are installed. A Huion without its driver is still a standard pen.
    const auto &chosen = config::input.pen_virtual_tablet_model;
    model_e m = chosen == "huion"  ? model_e::huion :
                chosen == "intuos" ? model_e::intuos :
                !wacom && huion    ? model_e::huion :
                                     model_e::intuos;
    g_wanted_model = m;
    usable = usbip && (m == model_e::huion ? (huion || chosen == "huion") : wacom);

    if (!logged || wacom != had_wacom || huion != had_huion || usbip != had_usbip) {
      logged = true;
      BOOST_LOG(info) << "Virtual tablet: Wacom driver "sv << (wacom ? "installed"sv : "not installed (free from wacom.com)"sv)
                      << ", Huion driver "sv << (huion ? "installed"sv : "not installed"sv) << ", usbip-win2 "sv
                      << (usbip ? "installed"sv : "not installed"sv) << ": pen input via "sv
                      << (usable ? "the virtual "s + model_name(m) : "Windows Ink"s);
    }
    return usable;
  }

  bool available() {
    static std::atomic<bool> usable {false};
    static std::once_flag once;
    std::call_once(once, [] {
      usable = refresh_available();
      // Again every 10 s, in the background: a driver installed later works from the next stream
      std::thread([] {
        for (;;) {
          std::this_thread::sleep_for(10s);
          usable = refresh_available();
        }
      }).detach();
    });
    return usable;
  }

  bool ready() {
    if (g_running) {
      return g_ready;
    }
    // Another instance serves the tablet (we're an extra screen): it says so with a named event.
    // Without the event (an older main instance) it's taken as ready, as before.
    static HANDLE event = nullptr;
    static ULONGLONG tried = 0;
    if (!event && GetTickCount64() - tried > 2000) {
      tried = GetTickCount64();
      event = OpenEventW(SYNCHRONIZE, FALSE, ready_event_name().c_str());
    }
    return !event || WaitForSingleObject(event, 0) == WAIT_OBJECT_0;
  }

  const std::array<uint8_t, 16> &pen_token() {
    static std::array<uint8_t, 16> token {};
    static std::once_flag once;
    std::call_once(once, [] {
      // An extra screen has it from the main instance (in the environment it was started with:
      // other users' programs can't read that); the main instance makes a new one each run
      char hex[64] = {};
      DWORD n = GetEnvironmentVariableA(TOKEN_ENV, hex, sizeof(hex));
      if (n == token.size() * 2) {
        for (size_t i = 0; i < token.size(); i++) {
          char byte[3] = {hex[i * 2], hex[i * 2 + 1], 0};
          token[i] = (uint8_t) std::strtoul(byte, nullptr, 16);
        }
        return;
      }
      std::random_device random;
      std::string text;
      for (auto &b : token) {
        b = (uint8_t) random();
        char byte[3];
        snprintf(byte, sizeof(byte), "%02x", b);
        text += byte;
      }
      SetEnvironmentVariableA(TOKEN_ENV, text.c_str());
    });
    return token;
  }

  void set_plugged(bool plugged) {
    if (!g_running) {
      return;  // the tablet lives in the main instance
    }
    g_want_plugged = plugged;
    std::thread(apply_plugged).detach();
  }

  void start() {
    if (g_running.exchange(true)) {
      return;
    }
    g_stopping = false;
    available();  // finds the drivers and the model
    pen_token();  // before the extra screens start: they inherit it
    if (!g_ready_event) {
      g_ready_event = CreateEventW(nullptr, TRUE, FALSE, ready_event_name().c_str());
    }

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    {
      std::lock_guard lg(g_mutex);
      set_model_locked(g_wanted_model);
      reset_features();
    }

    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // local only: nothing is exposed to the network

    g_listen = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    addr.sin_port = htons(USBIP_TCP_PORT);
    if (g_listen == INVALID_SOCKET || ::bind(g_listen, (sockaddr *) &addr, sizeof(addr)) != 0 || ::listen(g_listen, 4) != 0) {
      BOOST_LOG(error) << "Virtual tablet: can't listen on 127.0.0.1:"sv << USBIP_TCP_PORT << " ("sv << WSAGetLastError() << ')';
      if (g_listen != INVALID_SOCKET) {
        ::closesocket(g_listen);
        g_listen = INVALID_SOCKET;
      }
      g_running = false;
      return;
    }
    g_accept_thread = std::thread(accept_loop);

    g_udp = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    addr.sin_port = htons((u_short) config::input.pen_virtual_tablet_port);
    if (g_udp != INVALID_SOCKET && ::bind(g_udp, (sockaddr *) &addr, sizeof(addr)) == 0) {
      g_udp_thread = std::thread(udp_loop);
    } else {
      BOOST_LOG(warning) << "Virtual tablet: can't receive pen events on udp 127.0.0.1:"sv << config::input.pen_virtual_tablet_port
                         << " ("sv << WSAGetLastError() << "); only this instance's pen input will reach the tablet"sv;
      if (g_udp != INVALID_SOCKET) {
        ::closesocket(g_udp);
        g_udp = INVALID_SOCKET;
      }
    }

    BOOST_LOG(info) << "Virtual tablet: serving "sv << model().name << " on 127.0.0.1:"sv << USBIP_TCP_PORT;

    // An Intuos Pro repeats its battery status (every 10 s here, while the pen is away)
    g_battery_thread = std::thread([] {
      for (int tick = 1; !g_stopping; ++tick) {
        std::this_thread::sleep_for(1s);
        std::lock_guard lg(g_mutex);
        update_ready_locked();
        if (g_intuos && tick % 10 == 0 && g_data_mode == 2 && !g_pen.in_range && g_session && g_session->alive &&
            g_reports.size() < MAX_QUEUED_REPORTS) {
          g_reports.push_back({0x13, 100 | 0x80, 0, 0, 0, 0, 0, 0, 0});
          g_cv.notify_all();
        }
      }
    });
    // Back after a tablet driver crash (see watch_driver())
    std::thread(watch_driver, ++g_watch_generation).detach();

    // Unplugged until a stream starts (also removes one left plugged in by a previous run:
    // usbip-win2 reconnects that one by itself a few seconds after we start, so look again)
    g_want_plugged = false;
    std::thread([] {
      for (auto delay : {0s, 8s, 20s}) {
        std::this_thread::sleep_for(delay);
        if (g_stopping || g_want_plugged) {
          return;
        }
        apply_plugged();
      }
    }).detach();
  }

  void stop() {
    if (!g_running) {
      return;
    }
    g_stopping = true;
    g_watch_generation++;  // the driver watch ends
    if (g_listen != INVALID_SOCKET) {
      ::closesocket(g_listen);
      g_listen = INVALID_SOCKET;
    }
    if (g_udp != INVALID_SOCKET) {
      ::closesocket(g_udp);
      g_udp = INVALID_SOCKET;
    }
    {
      std::lock_guard lg(g_mutex);
      if (g_session && g_session->alive) {
        ::shutdown(g_session->sock, SD_BOTH);
      }
    }
    if (g_accept_thread.joinable()) {
      g_accept_thread.join();
    }
    if (g_udp_thread.joinable()) {
      g_udp_thread.join();
    }
    if (g_battery_thread.joinable()) {
      g_battery_thread.join();
    }
    g_running = false;
  }

  bool running() {
    return g_running;
  }

  void submit(const pen_input_t &pen_event, float x, float y) {
    std::lock_guard lg(g_mutex);
    pen_input_t pen = pen_event;

    // The other end of the pen while still in range: pens that become an eraser with a button do
    // that (Windows Ink pens), a Wacom pen can't, it has to be turned around. The Wacom driver
    // gets what a real tablet sends: the pen leaves, then the other end arrives.
    bool leaving = pen.eventType == LI_TOUCH_EVENT_HOVER_LEAVE || pen.eventType == LI_TOUCH_EVENT_CANCEL ||
                   pen.eventType == LI_TOUCH_EVENT_CANCEL_ALL;
    if (g_intuos && g_pen.in_range && !leaving && pen.toolType != g_pen.tool &&
        (pen.toolType == LI_TOOL_TYPE_PEN || pen.toolType == LI_TOOL_TYPE_ERASER)) {
      bool touching = g_pen.tip;
      g_pen.in_range = false;
      g_pen.tip = false;
      g_pen.pressure = 0.0f;
      queue_report_locked();
      if (touching && pen.eventType == LI_TOUCH_EVENT_MOVE) {
        pen.eventType = LI_TOUCH_EVENT_DOWN;  // the new end touches from the start
      }
    }

    g_pen.apply(pen, x, y);
    g_stats.last_x = x;
    g_stats.last_y = y;
    if (g_pen.tip && pen.eventType != LI_TOUCH_EVENT_BUTTON_ONLY) {
      g_stats.contact++;
      if (pen.pressureOrDistance <= 0.0f) {
        g_stats.contact_no_pressure++;  // the client didn't know the pressure
      } else {
        g_stats.min_pressure = std::min(g_stats.min_pressure, pen.pressureOrDistance);
        g_stats.max_pressure = std::max(g_stats.max_pressure, pen.pressureOrDistance);
      }
    }
    g_stats.buttons |= g_pen.buttons;
    g_stats.eraser |= g_pen.tool == LI_TOOL_TYPE_ERASER;
    queue_report_locked();
    count_event_locked();
  }
}  // namespace platf::virtual_tablet
