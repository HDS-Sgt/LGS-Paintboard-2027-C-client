#include "app/cli.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace paintboard;

namespace {

CliResult parse(std::vector<std::string> args) {
  std::vector<char*> argv;
  argv.reserve(args.size());
  for (std::string& arg : args)
    argv.push_back(arg.data());
  return parse_cli(static_cast<int>(argv.size()), argv.data());
}

void test_draw_and_flags() {
  CliResult result = parse({"paintboard_new", "--tokens", "/nonexistent",
                            "--draw", "1,2,FF0000", "--limit", "10",
                            "--paint-loop", "2", "--observe"});
  assert(result.ok);
  assert(result.config.draws.size() == 1);
  assert(result.config.draws[0].x == 1);
  assert(result.config.draws[0].y == 2);
  assert(result.config.draws[0].color == 0xFF0000FFu);
  assert(result.config.limit == 10);
  assert(result.config.paint_loop_ms == 2000);
  assert(result.config.observe);
}

void test_unknown_and_help() {
  CliResult unknown = parse({"paintboard_new", "--not-an-option"});
  assert(!unknown.ok);
  assert(!unknown.error.empty());

  CliResult help = parse({"paintboard_new", "--help"});
  assert(help.ok);
  assert(help.help);
}

void test_fake_flag() {
  CliResult result = parse({"paintboard_new", "--fake", "--fake-port",
                            "18444", "--draw", "1,1,FF0000"});
  assert(result.ok);
  assert(result.config.fake);
  assert(result.config.host == "127.0.0.1");
  assert(result.config.port == "18444");
  assert(!result.config.observe);
  assert(!result.config.tokens.empty());
  assert(result.config.tokens[0].group == Group::Paint);
}

void test_no_public() {
  unsetenv("IKAPB_TOKEN");

  CliResult work = parse({"paintboard_new", "--no-public", "--fake",
                          "--draw", "1,1,FF0000"});
  assert(work.ok);
  assert(work.config.no_public);
  assert(!work.config.observe);
  assert(!work.config.tokens.empty());

  CliResult override = parse({"paintboard_new", "--no-public", "--observe",
                              "--fake"});
  assert(override.ok);
  assert(override.config.no_public);
  assert(!override.config.observe);
  assert(!override.config.tokens.empty());

  CliResult no_token = parse(
      {"paintboard_new", "--no-public", "--tokens", "/dev/null"});
  assert(!no_token.ok);
  assert(no_token.error.find("paint token") != std::string::npos);

  CliResult board = parse({"paintboard_new", "--no-public", "--fake",
                           "--board-out", "/tmp/x.ppm"});
  assert(!board.ok);
  assert(board.error.find("public stream") != std::string::npos);
}

void test_scheduler_flag() {
  CliResult def = parse({"paintboard_new"});
  assert(def.ok);
  // 2026-12-24：默认调度器由 newsch1122 切换为 chaos-guard-v4。
  assert(def.config.scheduler == SchedulerKind::ChaosGuardV4);

  CliResult classic = parse({"paintboard_new", "--scheduler", "classic"});
  assert(classic.ok);
  assert(classic.config.scheduler == SchedulerKind::Classic);

  CliResult dashed = parse({"paintboard_new", "--scheduler", "new-sch1122"});
  assert(dashed.ok);
  assert(dashed.config.scheduler == SchedulerKind::NewSch1122);

  // 2026-12-22：对照/新增调度器迁入生产端，全部可从 CLI 选择。
  struct Case {
    const char* name;
    SchedulerKind kind;
  };
  const Case cases[] = {
      {"ref-py", SchedulerKind::RefPy},
      {"ref-go", SchedulerKind::RefGo},
      {"full-go", SchedulerKind::FullGo},
      {"chaos-guard", SchedulerKind::ChaosGuard},
      {"chaosGuard", SchedulerKind::ChaosGuard},
      {"chaos-guard-p02", SchedulerKind::ChaosGuardP02},
      {"chaos-guard-v2", SchedulerKind::ChaosGuardP02},
      {"chaos-guard-v3", SchedulerKind::ChaosGuardV3},
      {"chaos-guard-v4", SchedulerKind::ChaosGuardV4},
      {"chaosGuard-v4", SchedulerKind::ChaosGuardV4},
      {"naive", SchedulerKind::Naive},
  };
  for (const Case& c : cases) {
    CliResult r = parse({"paintboard_new", "--scheduler", c.name});
    assert(r.ok);
    assert(r.config.scheduler == c.kind);
  }

  CliResult bad = parse({"paintboard_new", "--scheduler", "bogus"});
  assert(!bad.ok);
  assert(bad.error.find("unknown scheduler") != std::string::npos);
}

} // namespace

int main() {
  test_draw_and_flags();
  test_unknown_and_help();
  test_fake_flag();
  test_no_public();
  test_scheduler_flag();
  std::puts("cli_test OK");
  return 0;
}
