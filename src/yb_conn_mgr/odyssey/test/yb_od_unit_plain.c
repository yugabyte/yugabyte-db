
/*
 * YB: Default OdUnit reporter, used when the host product supplies none. It
 * needs only a C compiler. Which tests run, and what makes one pass, has to stay
 * the same as in yb_od_unit.cc, which reports through gtest.
 */

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <odyssey_test.h>

#define TEST_TIMEOUT_SEC 60

static const char *current_suite = "OdUnit";
static int skipping;
static int passed;
static int failed;
static int disabled;

static void on_timeout(int signum)
{
	(void)signum;
	abort();
}

static void run_in_child(pid_t runner, void (*test_function)(void))
{
	/* Don't outlive a runner that was killed. */
	if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != runner)
		_exit(1);
	/* SIGALRM alone would kill a hung test without leaving a core. */
	signal(SIGALRM, on_timeout);
	alarm(TEST_TIMEOUT_SEC);
	test_function();
	alarm(0);
	/* exit() rather than _exit(), so that LeakSanitizer checks the child. */
	exit(0);
}

/* Tests open ./machinarium/<cert>; the certs are installed next to the binary. */
static void change_to_binary_dir(void)
{
	char path[PATH_MAX];
	ssize_t len = readlink("/proc/self/exe", path, sizeof(path) - 1);
	if (len > 0) {
		path[len] = '\0';
		*strrchr(path, '/') = '\0';
		if (chdir(path) == 0)
			return;
	}
	fprintf(stderr, "cannot change to the directory of the binary: %s\n",
		strerror(errno));
}

void yb_od_unit_init(int argc, char *argv[])
{
	(void)argc;
	(void)argv;
	/* stdout may be a pipe or a file; keep what an aborted test printed. */
	setvbuf(stdout, NULL, _IOLBF, 0);
	change_to_binary_dir();
}

void yb_od_unit_suite(const char *suite)
{
	current_suite = suite;
}

void yb_od_unit_disable(void)
{
	skipping = 1;
}

void yb_od_unit_enable(void)
{
	skipping = 0;
}

void yb_od_unit_run(const char *function, void (*test_function)(void))
{
	if (skipping) {
		printf("%s.%s: disabled\n", current_suite, function);
		disabled++;
		return;
	}

	pid_t runner = getpid();
	pid_t child = fork();
	if (child == 0)
		run_in_child(runner, test_function);

	int status;
	if (child == -1 || waitpid(child, &status, 0) != child) {
		printf("%s.%s: FAILED, cannot run it: %s\n", current_suite,
		       function, strerror(errno));
		failed++;
	} else if (WIFSIGNALED(status)) {
		printf("%s.%s: FAILED, killed by signal %d\n", current_suite,
		       function, WTERMSIG(status));
		failed++;
	} else if (WEXITSTATUS(status) != 0) {
		printf("%s.%s: FAILED, exit status %d\n", current_suite,
		       function, WEXITSTATUS(status));
		failed++;
	} else {
		printf("%s.%s: ok\n", current_suite, function);
		passed++;
	}
}

int yb_od_unit_finish(void)
{
	printf("%d passed, %d failed, %d disabled\n", passed, failed, disabled);
	return failed == 0 ? 0 : 1;
}
