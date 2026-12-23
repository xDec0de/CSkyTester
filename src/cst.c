#define CST_NO_MEMCHECK // The runner's own allocations are not the tests' to answer for
#include "cst.h"
#include <stdbool.h>
#include <time.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <limits.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <ctype.h>
#include <errno.h>

/*
 - cst_sighandler.c
 */

void	cst_init_sighandler(void);
void	cst_print_crashes(void);

/*
 - cst_memcheck.c
 */

void	cst_release_freed(void);

/*
 - Internal data
 */

typedef struct cst_test {
	const char		*category;
	const char		*name;
	void			(*func)(void);
	long			timeout;
	bool			executed;
	struct cst_test	*next;
}	cst_test;

typedef struct cst_hook {
	const char		*category;
	void			(*func)(void);
	struct cst_hook	*next;
}	cst_hook;

typedef enum cst_outcome {
	CST_RUNNING,
	CST_PASSED,
	CST_FAILED // The reason has already been printed
}	cst_outcome;

static size_t	CST_START_DATE = ULONG_MAX;
static cst_test	*CST_TESTS = NULL;
static cst_hook	*CST_AFTER_ALL = NULL;
static cst_hook	*CST_AFTER_EACH = NULL;
static cst_hook	*CST_BEFORE_ALL = NULL;
static cst_hook	*CST_BEFORE_EACH = NULL;
static bool		CST_SIGHANDLER = true;
static pid_t	CST_TEST_PID = 0; // Only set on the test's process
static long		CST_TIMEOUT_MS = 0;
static cst_outcome	*CST_OUTCOME = NULL; // Shared with the test's process

/*
 - Exposed variables
 */

char	*CST_TEST_NAME			= "";
char	*CST_FAIL_TIP			= NULL;
bool	CST_SHOW_FAIL_DETAILS	= true;
bool	CST_DO_BACKTRACE		= true;
bool	CST_MEMCHECK			= true;

bool	cst_is_on_test(void) {
	return CST_TEST_PID != 0;
}

// Forks made by the tested code don't get to decide
static void cst_set_outcome(cst_outcome outcome) {
	if (getpid() == CST_TEST_PID)
		*CST_OUTCOME = outcome;
}

void	cst_set_failed(void) {
	cst_set_outcome(CST_FAILED);
}

/*
 - Program exit util
 */

static void cst_free_hooks(cst_hook **lst) {
	for (cst_hook *hook = *lst, *tmp; hook != NULL; hook = tmp) {
		tmp = hook->next;
		free(hook);
	}
	*lst = NULL;
}

static void cst_free(void) {
	for (cst_test *test = CST_TESTS, *tmp; test != NULL; test = tmp) {
		tmp = test->next;
		free(test);
	}
	CST_TESTS = NULL;
	cst_free_hooks(&CST_AFTER_ALL);
	cst_free_hooks(&CST_AFTER_EACH);
	cst_free_hooks(&CST_BEFORE_ALL);
	cst_free_hooks(&CST_BEFORE_EACH);
}

static void	cst_exit(char *errmsg, int ec) {
	cst_free();
	if (errmsg != NULL)
		printf(CST_RED"CST Error"CST_GRAY": "CST_BRED"%s"CST_RES"\n", errmsg);
	fflush(stdout);
	_exit(ec);
}

/*
 - Time getter
 */

static size_t cst_now_ms(void) {
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) == -1)
		return (size_t) - 1;
	return ts.tv_sec * 1000 + (ts.tv_nsec / 1000000);
}

/*
 - Malloc util
 */

static void	*cst_malloc(size_t size) {
	void	*ptr;

	ptr = malloc(size);
	if (ptr != NULL)
		return (ptr);
	cst_exit("Malloc failed", 100);
	return (NULL);
}

/*
 - Assertion outcome
 */

void cst_assert_pass(void) {
	CST_FAIL_TIP = NULL;
}

void cst_assert_fail(void) {
	cst_set_failed();
	cst_check_leaks_before_exit();
	exit(EXIT_FAILURE);
}

void cst_print_fail_begin(void) {
	fprintf(stderr, CST_BRED"❌ %s"CST_RED, CST_TEST_NAME);
	if (CST_SHOW_FAIL_DETAILS)
		fprintf(stderr, CST_GRAY": "CST_RED);
}

void cst_print_fail_end(const char *func) {
	if (CST_SHOW_FAIL_DETAILS)
		fprintf(stderr, " from %s", func);
	if (CST_FAIL_TIP != NULL)
		fprintf(stderr, CST_GRAY" - "CST_RED"%s", CST_FAIL_TIP);
	fprintf(stderr, "\n"CST_RES);
	CST_FAIL_TIP = NULL;
}

/*
 - Test execution
 */

static void cst_run_hook(cst_hook *lst, const char *category) {
	for (cst_hook *hook = lst; hook != NULL; hook = hook->next) {
		if (hook->category == NULL || category == NULL) {
			if (hook->category == category)
				hook->func();
		} else if (strcmp(hook->category, category) == 0)
			hook->func();
	}
}

// An exit code of 0 is not enough, the tested code may have called exit(0)
static bool cst_test_passed(const cst_test *test, int status) {
	if (status == 0 && *CST_OUTCOME == CST_PASSED)
		return true;
	if (*CST_OUTCOME == CST_FAILED)
		return false;
	if (WIFSIGNALED(status))
		printf(CST_BRED"💥 %s "CST_GRAY"-"CST_RED" Killed by signal %i (%s)\n"CST_RES,
			test->name, WTERMSIG(status), strsignal(WTERMSIG(status)));
	else
		printf(CST_BRED"❌ %s "CST_GRAY"-"CST_RED" Exited with code %i %s the test finished\n"CST_RES,
			test->name, WEXITSTATUS(status), *CST_OUTCOME == CST_PASSED ? "after" : "before");
	return false;
}

static bool cst_run_test(cst_test *test) {
	pid_t	pid;

	*CST_OUTCOME = CST_RUNNING;
	fflush(stdout);
	pid = fork();
	if (pid == -1)
		cst_exit("Failed to fork", 2);
	if (pid == 0) {
		void (*func)(void) = test->func;
		CST_TEST_PID = getpid();
		CST_TEST_NAME = (char *) test->name;
		cst_free();
		func();
		cst_check_leaks_before_exit();
		cst_release_freed();
		fprintf(stderr, CST_GREEN"✅ %s\n"CST_RES, CST_TEST_NAME);
		cst_set_outcome(CST_PASSED);
		exit(EXIT_SUCCESS);
	} else {
		int ec = 0;
		test->executed = true;
		if (test->timeout < 0)
			test->timeout = CST_TIMEOUT_MS;
		if (test->timeout <= 0) {
			waitpid(pid, &ec, 0);
			return cst_test_passed(test, ec);
		}
		size_t start = cst_now_ms();
		while (true) {
			pid_t res = waitpid(pid, &ec, WNOHANG);
			if (res == -1)
				cst_exit("waitpid failed", 3);
			else if (res > 0)
				return cst_test_passed(test, ec);
			if ((cst_now_ms() - start) >= (size_t) test->timeout) {
				kill(pid, SIGKILL);
				waitpid(pid, &ec, 0);
				printf(CST_BRED"❌ %s "CST_GRAY"-"CST_RED" Timed out (%ld ms)\n"CST_RES, test->name, test->timeout);
				return false;
			}
			usleep(50);
		}
	}
}

static void cst_run_test_category(const char *name, size_t *failed) {
	printf("\n");
	cst_run_hook(CST_BEFORE_ALL, name);
	if (name[0] != '\0')
		printf(CST_BBLUE "%s" CST_GRAY ":" CST_RES "\n", name);
	for (cst_test *test = CST_TESTS; test != NULL; test = test->next) {
		if (strcmp(name, test->category) == 0) {
			cst_run_hook(CST_BEFORE_EACH, name);
			cst_run_hook(CST_BEFORE_EACH, NULL);
			if (!cst_run_test(test))
				(*failed)++;
			cst_print_crashes();
			cst_run_hook(CST_AFTER_EACH, name);
			cst_run_hook(CST_AFTER_EACH, NULL);
		}
	}
	cst_run_hook(CST_AFTER_ALL, name);
}

static size_t	cst_run_tests() {
	size_t	failed = 0;
	size_t	total = 0;

	CST_OUTCOME = mmap(NULL, sizeof(cst_outcome), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (CST_OUTCOME == MAP_FAILED)
		cst_exit("mmap failed", 4);
	cst_run_hook(CST_BEFORE_ALL, NULL);
	for (cst_test *tmp = CST_TESTS; tmp != NULL; tmp = tmp->next)
		total++;
	cst_run_test_category("", &failed);
	for (cst_test *test = CST_TESTS; test != NULL; test = test->next)
		if (!test->executed)
			cst_run_test_category(test->category, &failed);
	cst_run_hook(CST_AFTER_ALL, NULL);
	bool hooks_leaked = cst_has_leaks();
	CST_TEST_NAME = "Hooks";
	cst_print_leaks();
	if (failed == 0 && !hooks_leaked)
		printf(CST_BGREEN "\n✅ All %zu tests passed!", total);
	else
		printf(CST_BRED "\n❌ Failed " CST_BYELLOW "%zu" CST_GRAY "/" CST_YELLOW "%zu" CST_BRED " test(s)%s", failed, total,
			hooks_leaked ? ", hooks leaked memory" : "");
	printf(CST_GRAY " - " CST_YELLOW "%zums" CST_RES "\n", (cst_now_ms() - CST_START_DATE));
	return failed + hooks_leaked;
}

/*
 - Hook registration
 */

static void cst_register_hook(cst_hook **lst, const char *category, void (*func)(void)) {
	cst_hook	*hook = cst_malloc(sizeof(cst_hook));

	hook->category = category;
	hook->func = func;
	hook->next = NULL;
	while (*lst != NULL)
		lst = &(*lst)->next;
	*lst = hook;
}

void cst_register_after_all(const char *category, void (*func)(void)) {
	cst_register_hook(&CST_AFTER_ALL, category, func);
}

void cst_register_after_each(const char *category, void (*func)(void)) {
	cst_register_hook(&CST_AFTER_EACH, category, func);
}

void cst_register_before_all(const char *category, void (*func)(void)) {
	cst_register_hook(&CST_BEFORE_ALL, category, func);
}

void cst_register_before_each(const char *category, void (*func)(void)) {
	cst_register_hook(&CST_BEFORE_EACH, category, func);
}

/*
 - Test registration
 */

void cst_register_test(const char *category, const char *name, long timeout, void (*func)(void)) {
	cst_test	**last = &CST_TESTS;
	cst_test	*test;

	test = cst_malloc(sizeof(cst_test));
	test->category = category == NULL ? "" : category;
	test->name = name == NULL ? "???" : name;
	test->timeout = timeout;
	test->func = func;
	test->executed = false;
	test->next = NULL;
	while (*last != NULL)
		last = &(*last)->next;
	*last = test;
}

/*
 - Program entry point
 */

static void get_timeout(const char *timeout) {
	char	*end;

	errno = 0;
	CST_TIMEOUT_MS = strtol(timeout, &end, 10);
	// strtol would also take spaces and signs
	if (!isdigit((unsigned char) timeout[0]) || *end != '\0' || errno == ERANGE)
		cst_exit("Invalid -timeout value. Zero or a positive number is required", 1);
}

int main(int argc, char **argv) {
	CST_START_DATE = cst_now_ms();
	if (CST_TESTS == NULL)
		cst_exit("No tests to run", 1);
	for (int i = 1; i < argc; i++) {
		char *arg = argv[i];
		if (strcmp(arg, "-nomem") == 0 || strcmp(arg, "-nomemcheck") == 0)
			CST_MEMCHECK = false;
		else if (strcmp(arg, "-nobt") == 0 || strcmp(arg, "-nobacktrace") == 0)
			CST_DO_BACKTRACE = false;
		else if (strcmp(arg, "-nosig") == 0 || strcmp(arg, "-nosignal") == 0 || strcmp(arg, "-nosighandler") == 0)
			CST_SIGHANDLER = false;
		else if (strncmp(arg, "-timeout=", 9) == 0)
			get_timeout(arg + 9);
		else
			printf(CST_GRAY"["CST_BYELLOW"CST"CST_GRAY"] "CST_YELLOW"Ignored unknown argument"CST_GRAY": "CST_BYELLOW"%s"CST_RES"\n", arg);
	}
	if (CST_SIGHANDLER)
		cst_init_sighandler();
	size_t failed = cst_run_tests();
	cst_exit(NULL, failed > 255 ? 255 : failed); // Only 8 bits get to the shell, 256 would be a success
}
