#include "cst.h"
#include <execinfo.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

/*
 - From cst.c
 */

bool	cst_is_on_test(void);
bool	cst_is_on_fork(void);
void	cst_set_failed(void);

/*
 - From cst_backtrace.c
 */

int		cst_bt_capture(cst_frame *frames, int skip, bool crashed);
void	cst_bt_print(const cst_frame *frames, int size);

/*
 - Crash reports. A crash can happen anywhere, even inside malloc, so the
 - handler only takes note of it and the runner prints it
 */

#define CST_MAX_CRASHES 64 // Until the runner prints them, tested code may fork

typedef enum cst_crash_state {
	CST_CRASH_FREE,
	CST_CRASH_WRITING,
	CST_CRASH_READY
} cst_crash_state;

typedef struct cst_crash {
	cst_crash_state state;
	int signum;
	char name[256];
	bool on_fork;
	bool has_backtrace;
	int size;
	cst_frame frames[CST_MAX_BT];
} cst_crash;

static cst_crash *g_crashes = NULL; // Shared with the tests' processes
static pid_t g_runner = 0;

static cst_crash *new_crash(void) {
	for (int i = 0; i < CST_MAX_CRASHES; i++)
		if (__sync_bool_compare_and_swap(&g_crashes[i].state, CST_CRASH_FREE, CST_CRASH_WRITING))
			return &g_crashes[i];
	return NULL;
}

void cst_print_crashes(void) {
	if (g_crashes == NULL)
		return;
	for (int i = 0; i < CST_MAX_CRASHES; i++) {
		cst_crash *crash = &g_crashes[i];
		if (__atomic_load_n(&crash->state, __ATOMIC_ACQUIRE) != CST_CRASH_READY)
			continue;
		fprintf(stderr, CST_BRED"💥 %s "CST_GRAY"-"CST_RED" Crashed with signal %i (%s)%s\n"CST_RES,
			crash->name, crash->signum, strsignal(crash->signum), crash->on_fork ? " on a child process" : "");
		if (crash->has_backtrace)
			cst_bt_print(crash->frames, crash->size);
		__atomic_store_n(&crash->state, CST_CRASH_FREE, __ATOMIC_RELEASE);
	}
}

/*
 - Signal handlers
 */

// Die from it once the handler returns, so the runner can tell what happened
static void die_from(int signum) {
	signal(signum, SIG_DFL);
	raise(signum);
}

static void on_terminate(int signum) {
	if (getpid() != g_runner) {
		die_from(signum);
		return;
	}
	fprintf(stderr, CST_BRED"❌ CST terminated by signal %i (%s)\n"CST_RES, signum, strsignal(signum));
	_exit(EXIT_FAILURE);
}

// fflush could hang, and what a test printed right before crashing is what matters the most
static void write_pending_stdout(void) {
	ssize_t pending = stdout->_IO_write_ptr - stdout->_IO_write_base;

	if (pending > 0)
		pending = write(stdout->_fileno, stdout->_IO_write_base, pending);
	stdout->_IO_write_ptr = stdout->_IO_write_base; // Valgrind would write it again
}

static void on_timeout(int signum) {
	write_pending_stdout();
	die_from(signum);
}

// Only async-signal-safe functions here, anything else could hang
static void on_crash(int signum) {
	cst_crash *crash = new_crash();

	if (crash == NULL) {
		die_from(signum);
		return;
	}
	crash->signum = signum;
	strncpy(crash->name, CST_TEST_NAME, sizeof(crash->name) - 1);
	crash->on_fork = cst_is_on_fork();
	crash->has_backtrace = CST_DO_BACKTRACE;
	crash->size = 0;
	__atomic_store_n(&crash->state, CST_CRASH_READY, __ATOMIC_RELEASE);
	cst_set_failed();
	write_pending_stdout();
	// Last, as it crashes too if the memory is too corrupted
	if (CST_DO_BACKTRACE)
		crash->size = cst_bt_capture(crash->frames, 3, true); // Itself, this handler and the signal's frame
	if (!cst_is_on_test()) // A hook crashed, there is no one else to print it
		cst_print_crashes();
	_exit(EXIT_FAILURE);
}

// Crashes are handled on their own stack, as a stack overflow leaves no room for it
static void init_stack(void) {
	static char memory[64 * 1024];
	stack_t stack = {0};

	stack.ss_sp = memory;
	stack.ss_size = sizeof(memory);
	sigaltstack(&stack, NULL);
}

static void handle(int signum, void (*handler)(int)) {
	struct sigaction action = {0};

	action.sa_handler = handler;
	action.sa_flags = SA_RESTART | SA_ONSTACK;
	sigfillset(&action.sa_mask);
	sigaction(signum, &action, NULL);
}

void cst_init_sighandler(void) {
	void *addr;

	g_crashes = mmap(NULL, CST_MAX_CRASHES * sizeof(cst_crash), PROT_READ | PROT_WRITE,
		MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (g_crashes == MAP_FAILED) {
		g_crashes = NULL; // The runner still tells which signal killed a test
		return;
	}
	backtrace(&addr, 1); // The first call loads a library, which isn't safe on a handler
	init_stack();
	g_runner = getpid();
	// Crash signals
	handle(SIGABRT, on_crash);
	handle(SIGFPE,  on_crash);
	handle(SIGILL,  on_crash);
	handle(SIGSEGV, on_crash);
	handle(SIGBUS,  on_crash);
	handle(SIGVTALRM, on_timeout);
	// Interruptions / terminations
	handle(SIGINT,  on_terminate);
	handle(SIGTERM, on_terminate);
	handle(SIGQUIT, on_terminate);
	handle(SIGHUP,  on_terminate);
}
