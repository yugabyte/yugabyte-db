/*
 * YB: OdUnit runner. Registers each odyssey_test() with gtest and runs it in a
 * forked child, because the tests abort() at the first failed assertion.
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

#include <gtest/gtest.h>

extern "C" {
#include <odyssey_test.h>
}

namespace {

constexpr unsigned kTestTimeoutSec = 60;
constexpr auto kDataDir = "machinarium";

std::string current_suite = "OdUnit";
bool registering_disabled = false;

class OdUnitTest : public testing::Test {
 public:
  explicit OdUnitTest(void (*test_function)()) : test_function_(test_function) {}

  void TestBody() override {
    // exit() rather than _exit(), so that LeakSanitizer checks the child.
    const pid_t runner = getpid();
    ASSERT_EXIT({ RunInChild(runner); exit(0); }, testing::ExitedWithCode(0), "");
  }

 private:
  void RunInChild(pid_t runner) {
    // Don't outlive a runner that run-with-timeout killed.
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != runner) {
      _exit(1);
    }
    // SIGALRM alone would kill a hung test without leaving a core.
    signal(SIGALRM, [](int) { abort(); });
    alarm(kTestTimeoutSec);
    test_function_();
    alarm(0);
  }

  void (*test_function_)();
};

std::string ShortName(std::string_view function) {
  for (std::string_view prefix : {"machinarium_test_", "odyssey_test_"}) {
    if (function.substr(0, prefix.size()) == prefix) {
      return std::string(function.substr(prefix.size()));
    }
  }
  return std::string(function);
}

// Tests open ./machinarium/<cert>; the certs are installed next to the binary.
void LinkTestData() {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (fs::exists(kDataDir, ec)) {
    return;
  }
  auto exe = fs::read_symlink("/proc/self/exe", ec);
  if (!ec) {
    fs::create_directory_symlink(exe.parent_path() / kDataDir, kDataDir, ec);
  }
  if (ec) {
    fprintf(stderr, "cannot link %s: %s\n", kDataDir, ec.message().c_str());
  }
}

} // namespace

extern "C" void yb_od_unit_init(int argc, char *argv[]) {
  // stdout goes to a log file; keep what an aborted test printed.
  setvbuf(stdout, nullptr, _IOLBF, 0);

  testing::InitGoogleTest(&argc, argv);

  if (!GTEST_FLAG_GET(list_tests)) {
    LinkTestData();
  }
}

extern "C" void yb_od_unit_suite(const char *suite) {
  current_suite = suite;
}

extern "C" void yb_od_unit_disable(void) {
  registering_disabled = true;
}

extern "C" void yb_od_unit_enable(void) {
  registering_disabled = false;
}

extern "C" void yb_od_unit_run(const char *function, void (*test_function)(void)) {
  auto name = (registering_disabled ? "DISABLED_" : "") + ShortName(function);
  testing::RegisterTest(
      current_suite.c_str(), name.c_str(), nullptr, nullptr, __FILE__, __LINE__,
      [test_function]() -> OdUnitTest* { return new OdUnitTest(test_function); });
}

extern "C" int yb_od_unit_finish(void) {
  return RUN_ALL_TESTS();
}
