#pragma once

#include "fake_server/fake_server.hpp"

#include <csignal>

namespace paintboard::dev {

// 在调用线程里跑 curses 主循环；q / Q / Ctrl-C 退出，返回时把 stop 置 1。
// 返回 false 表示终端 curses 初始化失败（调用方可以退回无 TUI 模式）。
bool run_tui(FakeServer& server, const FakeServerConfig& config,
             volatile std::sig_atomic_t& stop);

} // namespace paintboard::dev
