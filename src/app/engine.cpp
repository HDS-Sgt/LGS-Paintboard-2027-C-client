#include "paintboard/engine.hpp"

#include "app/cli.hpp"
#include "net/public_client.hpp"
#include "net/transport.hpp"
#include "net/work_connection.hpp"
#include "scheduler/chaos_guard_scheduler.hpp"
#include "scheduler/classic_scheduler.hpp"
#include "scheduler/full_go_scheduler.hpp"
#include "scheduler/naive_scheduler.hpp"
#include "scheduler/new_sch1122.hpp"
#include "scheduler/ref_schedulers.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <thread>
#include <utility>

namespace paintboard {
namespace {

void sleep_ms(std::uint32_t ms) {
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

bool write_ppm(const std::string& path, const std::vector<std::uint8_t>& rgb,
               std::uint32_t width, std::uint32_t height) {
  if (path.empty() || rgb.size() !=
                          static_cast<std::size_t>(width) * height * 3) {
    return false;
  }
  std::FILE* file = std::fopen(path.c_str(), "wb");
  if (!file)
    return false;
  std::fprintf(file, "P6\n%u %u\n255\n", width, height);
  const std::size_t written =
      std::fwrite(rgb.data(), 1, rgb.size(), file);
  std::fclose(file);
  return written == rgb.size();
}

std::size_t group_index(Group group) {
  return static_cast<std::size_t>(group);
}

const char* scheduler_kind_name(SchedulerKind kind) {
  switch (kind) {
    case SchedulerKind::Classic:
      return "classic";
    case SchedulerKind::NewSch1122:
      return "newsch1122";
    case SchedulerKind::RefPy:
      return "ref-py";
    case SchedulerKind::RefGo:
      return "ref-go";
    case SchedulerKind::FullGo:
      return "full-go";
    case SchedulerKind::ChaosGuard:
      return "chaos-guard";
    case SchedulerKind::ChaosGuardP02:
      return "chaos-guard-p02";
    case SchedulerKind::ChaosGuardV3:
      return "chaos-guard-v3";
    case SchedulerKind::ChaosGuardV4:
      return "chaos-guard-v4";
    case SchedulerKind::Naive:
      return "naive";
  }
  return "unknown";
}

// 生产与测评共用 src/scheduler/ 下的同一份调度器实现；此处只按枚举选型。
std::unique_ptr<IScheduler> make_scheduler(SchedulerKind kind,
                                           SchedulerDeps deps) {
  switch (kind) {
    case SchedulerKind::Classic:
      return std::make_unique<ClassicScheduler>(deps);
    case SchedulerKind::NewSch1122:
      return std::make_unique<NewSch1122>(deps);
    case SchedulerKind::RefPy:
      return std::make_unique<RefPyScheduler>(deps);
    case SchedulerKind::RefGo:
      return std::make_unique<RefGoScheduler>(deps);
    case SchedulerKind::FullGo:
      return std::make_unique<FullGoScheduler>(deps);
    case SchedulerKind::ChaosGuard:
      return std::make_unique<ChaosGuardScheduler>(deps, false);
    case SchedulerKind::ChaosGuardP02:
      return std::make_unique<ChaosGuardScheduler>(deps, true);
    case SchedulerKind::ChaosGuardV3:
      return std::make_unique<ChaosGuardScheduler>(deps, true, true);
    case SchedulerKind::ChaosGuardV4:
      return std::make_unique<ChaosGuardScheduler>(deps, true, true, true);
    case SchedulerKind::Naive:
      return std::make_unique<NaiveScheduler>(deps);
  }
  return nullptr;
}

std::uint32_t backoff_ms(int failures, std::uint32_t base,
                         std::uint32_t cap) {
  const int shift = std::min(failures > 0 ? failures - 1 : 0, 6);
  const std::uint64_t delay = static_cast<std::uint64_t>(base) << shift;
  return static_cast<std::uint32_t>(
      std::min<std::uint64_t>(delay, cap));
}

} // namespace

Engine::Engine(Config config) : config_(std::move(config)) {
  SlotId slot = 0;
  for (const TokenEntry& entry : config_.tokens) {
    painters_.push_back(std::make_unique<TokenPainter>(
        slot++, entry.group, entry.token, entry.follow));
  }
  for (const auto& painter : painters_)
    painter_ptrs_.push_back(painter.get());
}

Engine::~Engine() {
  request_stop();
  if (public_thread_.joinable())
    public_thread_.join();
  if (scheduler_)
    scheduler_->stop();
  if (work_)
    work_->close();
}

void Engine::request_stop() {
  stop_.store(true);
  status_.stop.store(true);
}

void Engine::start_public() {
  if (public_thread_.joinable())
    return;
  public_client_ = std::make_unique<PublicClient>(config_, board_, status_, log_);
  public_thread_ = std::thread([this] { public_client_->run(); });
}

int Engine::run() {
  if (config_.tokens.empty() && !config_.no_public)
    config_.observe = true;
  if (config_.no_public && config_.tokens.empty()) {
    log_.logf("[main] --no-public needs at least one paint token\n");
    finish();
    return 2;
  }
  if (config_.no_public)
    log_.logf("[pub] disabled by --no-public\n");

  if (!config_.no_public && (config_.observe || config_.tokens.empty()))
    start_public();

  int rc = 0;
  if (!config_.tokens.empty())
    rc = run_work();

  if (config_.tokens.empty()) {
    while (!stop_.load() && !status_.stop.load())
      sleep_ms(50);
  }

  finish();
  return rc;
}

int Engine::run_work() {
  work_ = std::make_unique<WorkConnection>(
      painter_ptrs_,
      std::make_unique<TcpTransport>(config_.host, config_.port, config_.proxy),
      config_, status_, log_);

  bool prepared = false;
  bool started = false;
  bool connected = false;
  int failures = 0;

  const char* env_proxy = std::getenv("HTTPS_PROXY");
  if (env_proxy == nullptr) env_proxy = std::getenv("https_proxy");
  const char* proxy = config_.proxy.empty() ? env_proxy : config_.proxy.c_str();
  log_.logf("[work] proxy={}\n", proxy == nullptr ? "(none)" : proxy);
  const bool bind_wait = std::getenv("IKAPB_BIND_WAIT") != nullptr;
  auto cleanup_disconnect = [&]() {
    if (work_) {
      auto pending = work_->take_pending();
      if (scheduler_)
        scheduler_->on_disconnect(std::move(pending));
    }
    connected = false;
    started = false;
  };
  auto wait_retry = [&](std::uint32_t delay_ms) {
    std::uint32_t waited = 0;
    while (waited < delay_ms && !stop_.load() && !status_.stop.load() &&
           !status_.abort.load()) {
      const std::uint32_t step =
          std::min<std::uint32_t>(100, delay_ms - waited);
      sleep_ms(step);
      waited += step;
    }
  };

  while (!stop_.load() && !status_.stop.load() && !status_.abort.load()) {
    try {
      if (!connected) {
        work_->connect();
        const Rules rules = work_->rules();
        board_.apply_rules(rules);
        log_.logf("[work] RULES {}x{} radius={} tps={} slots={}\n",
                  rules.width, rules.height, rules.radius, rules.tps,
                  rules.max_slots);

        if (painter_ptrs_.size() > rules.max_slots) {
          log_.logf("[work] {} tokens > max_slots {}\n", painter_ptrs_.size(),
                    rules.max_slots);
          status_.abort.store(true);
          return 2;
        }

        if (!config_.dry_run && config_.image_path.empty() &&
            config_.draws.empty() && !config_.daemon) {
          log_.logf("[main] 没有目标图（--image/--draw），仅绑定后退出\n");
          config_.dry_run = true;
        }

        if (!config_.dry_run && !prepared) {
          const SchedulerDeps deps{queue_, painter_ptrs_, board_, config_,
                                   status_, log_};
          scheduler_ = make_scheduler(config_.scheduler, deps);
          log_.logf("[main] scheduler={}\n",
                    scheduler_kind_name(config_.scheduler));
          scheduler_->prepare();
          prepared = true;
        }

        work_->request_all_binds();
        work_->flush();
        log_.logf("[work] bind requests sent: {} token(s), awaiting results\n",
                  painter_ptrs_.size());
        connected = true;
        failures = 0;
      }

      while (!stop_.load() && !status_.stop.load() &&
             !status_.abort.load()) {
        auto event = work_->poll(std::chrono::milliseconds(50));
        if (event) {
          board_.apply_sonar(event->sonar);
          if (scheduler_)
            scheduler_->on_tick(*event);
          if (config_.dry_run && !bind_wait) {
            log_.logf("[work] dry-run: first TICK received\n");
            return 0;
          }
        }

        if (config_.dry_run && bind_wait && work_->binds_settled()) {
          std::size_t bound = 0;
          for (const IPainter* painter : painter_ptrs_)
            if (painter && painter->view().bound) ++bound;
          log_.logf("[work] bind wait done: {}/{} bound, {} failed\n", bound,
                    painter_ptrs_.size(), work_->bind_fail_count());
          return 0;
        }

        if (scheduler_ && !started && work_->binds_settled()) {
          std::size_t bound = 0;
          std::size_t failed_total = 0;
          std::string failed_slots;
          for (std::size_t i = 0; i < painter_ptrs_.size(); ++i) {
            const IPainter* painter = painter_ptrs_[i];
            if (painter && painter->view().bound) {
              ++bound;
            } else {
              ++failed_total;
              if (failed_total <= 40) {
                if (!failed_slots.empty())
                  failed_slots += ' ';
                failed_slots += std::to_string(i);
              }
            }
          }
          log_.logf("[work] bind settled: {}/{} bound, {} failed\n", bound,
                    painter_ptrs_.size(), work_->bind_fail_count());
          if (failed_total > 0) {
            const auto brk = work_->bind_fail_breakdown();
            log_.logf(
                "[work] bind failed slots: {}{} "
                "(bad_token={} banned={} ip_limit={} closed={} other={})\n",
                failed_slots, failed_total > 40 ? " ..." : "", brk.bad_token,
                brk.banned, brk.ip_limit, brk.closed, brk.other);
          }
          if (bound == 0) {
            log_.logf("[work] no token bound; aborting\n");
            status_.abort.store(true);
            return 2;
          }
          scheduler_->on_all_bound();
          started = true;
        }

        if (scheduler_) {
          scheduler_->step(work_->now());
          work_->flush();
          if (config_.limit && status_.painted.load() >= config_.limit)
            return 0;
          if (scheduler_->done() && work_->pending_paint_count() == 0) {
            log_.logf("[work] scheduler done painted={} limit={}\n",
                      status_.painted.load(), config_.limit);
            return 0;
          }
        } else {
          work_->flush();
        }
      }
      return 0;
    } catch (const WebSocketClosed& closed) {
      cleanup_disconnect();
      const std::uint16_t code = closed.code();
      log_.logf("[work] closed code={}\n", code);
      if (code == 4005) {
        log_.logf("[work] IP banned (4005); stop reconnecting\n");
        status_.abort.store(true);
        return 2;
      }
      ++failures;
      if (!stop_.load() && !status_.stop.load() && !status_.abort.load()) {
        // 4000/4002 计违规（10 次/10 分钟封 IP），长退避避免刷停；
        // 4003/4004 属可恢复断开，按普通指数退避重连。
        const bool violation = code == 4000 || code == 4002;
        const std::uint32_t delay =
            backoff_ms(failures, violation ? 30000u : 1000u,
                       violation ? 300000u : 60000u);
        log_.logf("[work] reconnect in {}ms (retry {})\n", delay, failures);
        wait_retry(delay);
      }
    } catch (const std::exception& error) {
      cleanup_disconnect();
      ++failures;
      if (!stop_.load() && !status_.stop.load() && !status_.abort.load()) {
        const std::uint32_t delay = backoff_ms(failures, 1000u, 60000u);
        log_.logf("[work] {} (retry {}, reconnect in {}ms)\n", error.what(),
                  failures, delay);
        wait_retry(delay);
      }
    }
  }
  return 0;
}

void Engine::finish() {
  request_stop();
  if (public_client_)
    public_client_->request_stop();
  if (public_thread_.joinable())
    public_thread_.join();
  if (scheduler_)
    scheduler_->stop();
  if (work_)
    work_->close();

  if (!config_.sonar_out.empty()) {
    std::vector<std::uint8_t> rgb;
    const BoardView view = board_.view();
    if (board_.copy_sonar_rgb(rgb) &&
        write_ppm(config_.sonar_out, rgb, view.rules.width,
                  view.rules.height)) {
      log_.logf("[ppm] wrote {} ({}x{})\n", config_.sonar_out,
                view.rules.width, view.rules.height);
    } else {
      log_.logf("[ppm] cannot write sonar {}\n", config_.sonar_out);
    }
  }

  if (!config_.board_out.empty() && config_.observe) {
    std::vector<std::uint8_t> rgb;
    const BoardView view = board_.view();
    if (board_.copy_canvas_rgb(rgb) &&
        write_ppm(config_.board_out, rgb, view.rules.width,
                  view.rules.height)) {
      log_.logf("[ppm] wrote {} ({}x{})\n", config_.board_out,
                view.rules.width, view.rules.height);
    } else {
      log_.logf("[ppm] cannot write board {}\n", config_.board_out);
    }
  }

  const SchedulerStats stats =
      scheduler_ ? scheduler_->stats() : SchedulerStats{};
  log_.logf(
      "[main] painted={} passes={} ok[paint={} repair={} sonar={}] "
      "sent[paint={} repair={} sonar={}] {}\n",
      status_.painted.load(),
      stats.passes ? stats.passes : status_.passes.load(),
      status_.ok[group_index(Group::Paint)].load(),
      status_.ok[group_index(Group::Repair)].load(),
      status_.ok[group_index(Group::Sonar)].load(),
      status_.sent[group_index(Group::Paint)].load(),
      status_.sent[group_index(Group::Repair)].load(),
      status_.sent[group_index(Group::Sonar)].load(),
      status_.abort.load() ? "aborted" : (config_.dry_run ? "dry-run" : "done"));
}

} // namespace paintboard
