#include "app/cli.hpp"
#include "paintboard/engine.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <utility>

namespace {

paintboard::Engine* g_engine = nullptr;

extern "C" void handle_stop_signal(int) {
  if (g_engine)
    g_engine->request_stop();
}

} // namespace

int main(int argc, char** argv) {
  paintboard::CliResult parsed = paintboard::parse_cli(argc, argv);
  if (!parsed.ok) {
    std::fprintf(stderr, "%s\n", parsed.error.c_str());
    paintboard::print_usage(argv[0]);
    return 2;
  }
  if (parsed.help) {
    paintboard::print_usage(argv[0]);
    return 0;
  }

  std::signal(SIGINT, handle_stop_signal);
  std::signal(SIGTERM, handle_stop_signal);

  if (parsed.config.fake) {
    const std::string& cert = parsed.config.fake_cert;
    if (::access(cert.c_str(), R_OK) != 0) {
      std::fprintf(stderr,
                   "fake certificate not readable: %s\n"
                   "run `make fake-server` first, or pass --fake-cert <file>\n",
                   cert.c_str());
      return 2;
    }
    // websock.hpp 会直接读这些环境变量：代理会把 127.0.0.1 绕到代理上，
    // IKAPB_HOST_IP 会把本地 host 钉成线上 IP，IKAPB_DNS_FAMILY=6 会让
    // 127.0.0.1 的解析失败。--fake 明确要求走本地直连，所以在进程内清掉。
    setenv("SSL_CERT_FILE", cert.c_str(), 1);
    unsetenv("HTTPS_PROXY");
    unsetenv("https_proxy");
    unsetenv("ALL_PROXY");
    unsetenv("all_proxy");
    unsetenv("IKAPB_HOST_IP");
    unsetenv("IKAPB_DNS_FAMILY");
    std::fprintf(stderr, "[fake] %s:%s cert=%s\n",
                 parsed.config.host.c_str(), parsed.config.port.c_str(),
                 cert.c_str());
  }

  paintboard::Engine engine(std::move(parsed.config));
  g_engine = &engine;
  const int rc = engine.run();
  g_engine = nullptr;
  return rc;
}
