// 假服务端 TUI：PDCursesMod 的 VT 端口，纯终端、无额外图形依赖。
#include "fake_server/tui.hpp"

#include <curses.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace paintboard::dev {
namespace {

constexpr int kPixelPairBase = 1; // 1..8：画布近似色
constexpr int kUiGood = 20;
constexpr int kUiWarn = 21;
constexpr int kUiBad = 22;
constexpr int kUiInfo = 23;
constexpr int kUiAccent = 24;

struct Rgb {
  int r;
  int g;
  int b;
};

const Rgb kPalette[8] = {
    {0, 0, 0},     {205, 49, 49},  {13, 188, 121}, {229, 229, 16},
    {36, 114, 200}, {188, 63, 188}, {17, 168, 205}, {229, 229, 229},
};

int pixel_pair(std::uint32_t color) {
  const int r = static_cast<int>(color & 0xFF);
  const int g = static_cast<int>((color >> 8) & 0xFF);
  const int b = static_cast<int>((color >> 16) & 0xFF);
  int best = 1;
  int best_distance = 1 << 30;
  for (int i = 0; i < 8; ++i) {
    const int dr = r - kPalette[i].r;
    const int dg = g - kPalette[i].g;
    const int db = b - kPalette[i].b;
    const int distance = dr * dr + dg * dg + db * db;
    if (distance < best_distance) {
      best_distance = distance;
      best = i + 1;
    }
  }
  return best;
}

void init_colors() {
  if (!has_colors())
    return;
  start_color();
  use_default_colors();
  for (int i = 0; i < 8; ++i)
    init_pair(static_cast<short>(kPixelPairBase + i), COLOR_BLACK,
              static_cast<short>(i));
  init_pair(kUiGood, COLOR_GREEN, COLOR_BLACK);
  init_pair(kUiWarn, COLOR_YELLOW, COLOR_BLACK);
  init_pair(kUiBad, COLOR_RED, COLOR_BLACK);
  init_pair(kUiInfo, COLOR_CYAN, COLOR_BLACK);
  init_pair(kUiAccent, COLOR_MAGENTA, COLOR_BLACK);
}

int event_pair(TraceKind kind) {
  switch (kind) {
    case TraceKind::PaintOk:
    case TraceKind::Bind:
    case TraceKind::Rules:
      return kUiGood;
    case TraceKind::PaintCooling:
      return kUiWarn;
    case TraceKind::PaintSlotInvalid:
    case TraceKind::Error:
    case TraceKind::BindLost:
      return kUiBad;
    case TraceKind::Sonar:
    case TraceKind::BatchRecv:
    case TraceKind::TickSent:
    case TraceKind::SnapshotSent:
    case TraceKind::PublicSent:
      return kUiInfo;
    case TraceKind::ClientConnect:
    case TraceKind::ClientDisconnect:
    case TraceKind::Unbind:
      return kUiAccent;
  }
  return 0;
}

void put_text(int y, int x, int cols, const std::string& text,
              chtype attr = A_NORMAL) {
  if (y < 0 || x < 0 || x >= cols)
    return;
  const int room = cols - x - 1; // 留最后一列，避免底行滚屏
  if (room <= 0)
    return;
  if (attr)
    attron(attr);
  mvaddnstr(y, x, text.c_str(), room);
  if (attr)
    attroff(attr);
}

void separator(int y, int cols) {
  if (y < 0 || y >= LINES)
    return;
  mvhline(y, 0, ACS_HLINE, std::max(1, cols - 1));
}

std::string duration_text(std::uint64_t us) {
  const std::uint64_t total = us / 1000000ull;
  const std::uint64_t h = total / 3600;
  const std::uint64_t m = (total / 60) % 60;
  const std::uint64_t s = total % 60;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%02llu:%02llu:%02llu",
                static_cast<unsigned long long>(h),
                static_cast<unsigned long long>(m),
                static_cast<unsigned long long>(s));
  return buf;
}

std::string rate_text(double rate) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.1f", rate);
  return buf;
}

std::string short_uid(std::uint64_t uid) {
  if (uid == 0)
    return "-";
  char buf[24];
  std::snprintf(buf, sizeof(buf), "%08llx",
                static_cast<unsigned long long>(uid & 0xFFFFFFFFull));
  return buf;
}

std::string event_text(const TraceEvent& event, std::uint64_t started_us) {
  char buf[256] = {};
  const double t = static_cast<double>(event.t_us - started_us) / 1e6;
  std::string out;
  const char* name = trace_kind_name(event.kind);

  switch (event.kind) {
    case TraceKind::Rules:
      std::snprintf(buf, sizeof(buf), "%8.3fs %-15s %ux%u", t, name, event.a,
                    event.b);
      break;
    case TraceKind::ClientConnect:
    case TraceKind::ClientDisconnect:
    case TraceKind::Unbind:
      std::snprintf(buf, sizeof(buf), "%8.3fs %-15s slot=%u uid=%s", t, name,
                    static_cast<unsigned>(event.slot),
                    short_uid(event.uid).c_str());
      break;
    case TraceKind::BatchRecv:
      std::snprintf(buf, sizeof(buf), "%8.3fs %-15s nb=%u np=%u", t, name,
                    event.a, event.b);
      break;
    case TraceKind::Bind:
    case TraceKind::BindLost:
      std::snprintf(buf, sizeof(buf), "%8.3fs %-15s slot=%u uid=%s", t, name,
                    static_cast<unsigned>(event.slot),
                    short_uid(event.uid).c_str());
      break;
    case TraceKind::PaintOk:
    case TraceKind::PaintSlotInvalid:
      std::snprintf(buf, sizeof(buf),
                    "%8.3fs %-15s slot=%u uid=%s idx=%u color=#%06X", t, name,
                    static_cast<unsigned>(event.slot),
                    short_uid(event.uid).c_str(), event.idx,
                    event.color & 0xFFFFFF);
      break;
    case TraceKind::PaintCooling:
      std::snprintf(buf, sizeof(buf),
                    "%8.3fs %-15s slot=%u uid=%s idx=%u wait=%.1fms", t, name,
                    static_cast<unsigned>(event.slot),
                    short_uid(event.uid).c_str(), event.idx,
                    static_cast<double>(event.value) / 1000.0);
      break;
    case TraceKind::Sonar:
      std::snprintf(buf, sizeof(buf),
                    "%8.3fs %-15s slot=%u uid=%s center=%u r=%llu", t, name,
                    static_cast<unsigned>(event.slot),
                    short_uid(event.uid).c_str(), event.idx,
                    static_cast<unsigned long long>(event.value));
      break;
    case TraceKind::TickSent:
      std::snprintf(buf, sizeof(buf),
                    "%8.3fs %-15s tick=%llu results=%u brushes=%u", t, name,
                    static_cast<unsigned long long>(event.tick), event.a,
                    event.b);
      break;
    case TraceKind::SnapshotSent:
      std::snprintf(buf, sizeof(buf),
                    "%8.3fs %-15s ver=%llu %ux%u bytes=%llu", t, name,
                    static_cast<unsigned long long>(event.tick), event.a,
                    event.b, static_cast<unsigned long long>(event.value));
      break;
    case TraceKind::PublicSent:
      std::snprintf(buf, sizeof(buf),
                    "%8.3fs %-15s to=%llu n=%llu", t, name,
                    static_cast<unsigned long long>(event.tick),
                    static_cast<unsigned long long>(event.value));
      break;
    case TraceKind::Error:
      std::snprintf(buf, sizeof(buf), "%8.3fs %-15s %s", t, name,
                    event.detail.c_str());
      break;
  }
  out = buf;
  return out;
}

void draw_canvas(const FakeServerSnapshot& snap, int top, int bottom, int cols) {
  const int available_rows = bottom - top;
  if (available_rows <= 0 || cols <= 1 || snap.width == 0 || snap.height == 0)
    return;

  put_text(top, 0, cols, "canvas", A_BOLD);
  const int pixel_top = top + 1;
  const int pixel_rows = available_rows - 1;
  if (pixel_rows <= 0)
    return;

  const int draw_cols = std::min<int>(cols - 1, snap.width);
  const int draw_rows = std::min<int>(pixel_rows, snap.height);
  const int sx_step = std::max(1, static_cast<int>(snap.width) / draw_cols);
  const int sy_step = std::max(1, static_cast<int>(snap.height) / draw_rows);

  for (int y = 0; y < draw_rows; ++y) {
    const int sy = std::min<int>(y * sy_step, snap.height - 1);
    for (int x = 0; x < draw_cols; ++x) {
      const int sx = std::min<int>(x * sx_step, snap.width - 1);
      const std::uint32_t color =
          snap.canvas[static_cast<std::size_t>(sy) * snap.width + sx];
      if (color == 0) {
        put_text(pixel_top + y, x, cols, ".", A_DIM);
      } else if (has_colors()) {
        attron(COLOR_PAIR(pixel_pair(color)));
        mvaddch(pixel_top + y, x, ' ');
        attroff(COLOR_PAIR(pixel_pair(color)));
      } else {
        put_text(pixel_top + y, x, cols, "#");
      }
    }
  }
}

void draw_snapshot(const FakeServerSnapshot& snap,
                   const FakeServerConfig& config, double ok_rate,
                   double cooling_rate, double batch_rate, int cols) {
  erase();

  put_text(0, 0, cols,
           "fake-server  " + config.host + ":" +
               std::to_string(config.port) + "  canvas " +
               std::to_string(snap.width) + "x" + std::to_string(snap.height) +
               "  radius " + std::to_string(snap.radius) + "  slots " +
               std::to_string(snap.active_bindings) + "/" +
               std::to_string(snap.max_slots) +
               (config.frame_enabled
                    ? "  frame 127.0.0.1:" + std::to_string(config.frame_port)
                    : ""),
           A_BOLD);
  put_text(1, 0, cols,
           "uptime " + duration_text(snap.now_us - snap.started_us) +
               "  client " + (snap.client_connected ? "CONNECTED" : "idle") +
               "  tick " + std::to_string(snap.current_tick) + "  conns " +
               std::to_string(snap.connections));

  separator(2, cols);

  put_text(3, 0, cols,
           "BATCH " + std::to_string(snap.batches) + "  TICK " +
               std::to_string(snap.ticks) + "  bind " +
               std::to_string(snap.bind_ok));
  put_text(4, 0, cols,
           "OK " + std::to_string(snap.ok_paints) + "  cooling " +
               std::to_string(snap.cooling) + "  invalid " +
               std::to_string(snap.invalid_paints));
  put_text(5, 0, cols, "rates  ok " + rate_text(ok_rate) +
                               "/s  cooling " + rate_text(cooling_rate) +
                               "/s  batch " + rate_text(batch_rate) + "/s",
           A_BOLD);

  if (!snap.error.empty())
    put_text(6, 0, cols, "error: " + snap.error, COLOR_PAIR(kUiBad) | A_BOLD);
  separator(7, cols);

  const int recent_top = 8;
  const int recent_rows = std::max(3, std::min(12, (LINES - recent_top) / 2));
  put_text(recent_top, 0, cols, "recent operations", A_BOLD);
  int row = recent_top + 1;
  for (auto it = snap.recent.rbegin();
       it != snap.recent.rend() && row < recent_top + 1 + recent_rows;
       ++it, ++row) {
    put_text(row, 0, cols, event_text(*it, snap.started_us),
             COLOR_PAIR(event_pair(it->kind)));
  }

  const int canvas_top = recent_top + 1 + recent_rows + 1;
  const int footer = LINES - 1;
  if (canvas_top + 2 < footer)
    draw_canvas(snap, canvas_top, footer, cols);

  std::string trace = config.trace_path.empty() ? "(memory only)" : config.trace_path;
  put_text(footer, 0, cols,
           "q quit  |  trace " + trace + "  |  PDCursesMod", A_DIM);
}

} // namespace

bool run_tui(FakeServer& server, const FakeServerConfig& config,
             volatile std::sig_atomic_t& stop) {
  if (initscr() == nullptr) {
    std::fprintf(stderr, "TUI unavailable: initscr failed\n");
    return false;
  }
  cbreak();
  noecho();
  keypad(stdscr, TRUE);
  nodelay(stdscr, TRUE);
  curs_set(0);
  init_colors();

  std::uint64_t prev_ok = 0;
  std::uint64_t prev_cooling = 0;
  std::uint64_t prev_batches = 0;
  auto prev_time = std::chrono::steady_clock::now();
  double ok_rate = 0.0;
  double cooling_rate = 0.0;
  double batch_rate = 0.0;

  while (!stop) {
    const int key = getch();
    if (key == 'q' || key == 'Q' || key == 3) {
      stop = 1;
      break;
    }
    if (server.has_error()) {
      stop = 1;
      break;
    }

    const FakeServerSnapshot snap = server.snapshot(80);
    const auto now = std::chrono::steady_clock::now();
    const double elapsed =
        std::chrono::duration<double>(now - prev_time).count();
    if (elapsed >= 1.0) {
      ok_rate = (snap.ok_paints - prev_ok) / elapsed;
      cooling_rate = (snap.cooling - prev_cooling) / elapsed;
      batch_rate = (snap.batches - prev_batches) / elapsed;
      prev_ok = snap.ok_paints;
      prev_cooling = snap.cooling;
      prev_batches = snap.batches;
      prev_time = now;
    }

    int rows = 0;
    int cols = 0;
    getmaxyx(stdscr, rows, cols);
    (void)rows;
    draw_snapshot(snap, config, ok_rate, cooling_rate, batch_rate, cols);
    refresh();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }

  endwin();
  return true;
}

} // namespace paintboard::dev
