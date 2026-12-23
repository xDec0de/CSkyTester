#define CST_NO_MEMCHECK  // Prevent recursive macro expansion
#include "cst.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <pthread.h>

/*
 - From cst.c
 */

bool	cst_is_on_fork(void);
void	cst_set_failed(void);

/*
 - Allocation tracking structure
 */

typedef struct cst_alloc {
	void *ptr;
	size_t size;
	const char *file;
	int line;
	bool freed;
	int forks; // The owner's g_forks, as forks inherit the list but not the duty to free it
	struct cst_alloc *prev;  // Newest first, what the leak report walks
	struct cst_alloc *next;
	struct cst_alloc *chain; // Same bucket
} cst_alloc;

typedef struct cst_alloc_list {
	cst_alloc *newest;
	cst_alloc *oldest;
} cst_alloc_list;

// Untouched buckets are never paged in, so a big table costs nothing up front
#define CST_BUCKETS 65536 // 16 bits, see bucket_of

// Memory that freed blocks can hold before the oldest ones are really freed
#define CST_MAX_HELD (64 * 1024 * 1024)

#define CST_FREED_BYTE 0xDD

static cst_alloc_list g_allocs;
static cst_alloc_list g_freed;
static size_t g_held = 0;
static cst_alloc *g_buckets[CST_BUCKETS];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER; // Taken by the public API only
static int g_forks = 0; // How many forks away from the runner this process is

static cst_alloc **bucket_of(const void *ptr) {
	// Multiplied to spread them, as blocks are often a power of 2 apart
	return &g_buckets[((uint64_t) (uintptr_t) ptr * 0x9E3779B97F4A7C15) >> 48];
}

/*
 - Helpers: Threads & forks
 */

static void lock(void) {
	pthread_mutex_lock(&g_lock);
}

static void unlock(void) {
	pthread_mutex_unlock(&g_lock);
}

static void on_forked(void) {
	g_forks++;
	unlock();
}

// A fork while another thread holds the lock would leave it locked forever
__attribute__((constructor))
static void init_forks(void) {
	pthread_atfork(lock, unlock, on_forked);
}

/*
 - Helpers: Lists
 */

static void list_add(cst_alloc_list *list, cst_alloc *node) {
	node->prev = NULL;
	node->next = list->newest;
	if (node->next)
		node->next->prev = node;
	else
		list->oldest = node;
	list->newest = node;
}

static void list_remove(cst_alloc_list *list, cst_alloc *node) {
	if (node->prev)
		node->prev->next = node->next;
	else
		list->newest = node->next;
	if (node->next)
		node->next->prev = node->prev;
	else
		list->oldest = node->prev;
}

/*
 - Helpers: Tracking
 */

static void track_alloc(void *ptr, size_t size, int forks, const char *file, int line) {
	if (!ptr || !CST_MEMCHECK)
		return;
	
	cst_alloc *node = malloc(sizeof(cst_alloc));
	if (!node) {
		fprintf(stderr, CST_BRED"CST: Failed to allocate tracking node\n"CST_RES);
		cst_set_failed();
		unlock(); // The leak report on exit needs it
		exit(EXIT_FAILURE);
	}
	
	node->ptr = ptr;
	node->size = size;
	node->file = file;
	node->line = line;
	node->freed = false;
	node->forks = forks;
	list_add(&g_allocs, node);

	cst_alloc **bucket = bucket_of(ptr);
	node->chain = *bucket;
	*bucket = node;
}

static void forget_alloc(cst_alloc *node) {
	cst_alloc **curr = bucket_of(node->ptr);

	while (*curr != node)
		curr = &(*curr)->chain;
	*curr = node->chain;
	list_remove(node->freed ? &g_freed : &g_allocs, node);
	free(node);
}

// NULL if CST didn't allocate it (strdup, getline, libraries...)
static cst_alloc *find_alloc(const void *ptr, const char *file, int line) {
	cst_alloc *node = *bucket_of(ptr);

	while (node && node->ptr != ptr)
		node = node->chain;
	if (node && node->freed) {
		fprintf(stderr, CST_BRED"💥 %s "CST_GRAY"-"CST_RED" Double free at %s:%d"CST_RES"\n",
				CST_TEST_NAME, file, line);
		cst_set_failed();
		unlock(); // The leak report on exit needs it
		exit(EXIT_FAILURE);
	}
	return node;
}

/*
 - Helpers: Freed blocks. They are held for a while instead of being freed, as
 - an address that strdup & co. could reuse says nothing about a double free
 */

// Valgrind and ASan already do this, holding blocks would only blind them
static size_t max_held(void) {
	extern void __asan_init(void) __attribute__((weak));
	const char *preload = getenv("LD_PRELOAD");

	if (__asan_init || (preload && strstr(preload, "vgpreload")))
		return 0;
	return CST_MAX_HELD;
}

static void release_freed(size_t max) {
	while (g_freed.oldest && g_held > max) {
		cst_alloc *node = g_freed.oldest;
		void *ptr = node->ptr;

		g_held -= node->size + sizeof(cst_alloc);
		forget_alloc(node);
		free(ptr);
	}
}

static void hold_freed(cst_alloc *node) {
	memset(node->ptr, CST_FREED_BYTE, node->size);
	list_remove(&g_allocs, node);
	node->freed = true;
	list_add(&g_freed, node);
	g_held += node->size + sizeof(cst_alloc);
	release_freed(max_held());
}

// Lets libc check the blocks for corruption
void cst_release_freed(void) {
	lock();
	release_freed(0);
	unlock();
}

/*
 - Public API: Tracked allocations
 */

void* cst_malloc_impl(size_t size, const char *file, int line) {
	void *ptr = malloc(size);
	lock();
	track_alloc(ptr, size, g_forks, file, line);
	unlock();
	return ptr;
}

void* cst_calloc_impl(size_t nmemb, size_t size, const char *file, int line) {
	void *ptr = calloc(nmemb, size);
	lock();
	track_alloc(ptr, nmemb * size, g_forks, file, line);
	unlock();
	return ptr;
}

void* cst_realloc_impl(void *ptr, size_t size, const char *file, int line) {
	if (ptr && size == 0) {
		cst_free_impl(ptr, file, line);
		return NULL;
	}

	lock();
	cst_alloc *node = ptr ? find_alloc(ptr, file, line) : NULL;
	void *new_ptr = node ? malloc(size) : realloc(ptr, size);
	if (new_ptr) { // Otherwise the original block is still valid
		track_alloc(new_ptr, size, node ? node->forks : g_forks, file, line);
		if (node) {
			memcpy(new_ptr, ptr, node->size < size ? node->size : size);
			hold_freed(node);
		}
	}
	unlock();
	return new_ptr;
}

void cst_free_impl(void *ptr, const char *file, int line) {
	if (!ptr)
		return;

	lock();
	cst_alloc *node = find_alloc(ptr, file, line);
	if (node)
		hold_freed(node);
	else
		free(ptr);
	unlock();
}

/*
 - Public API: Manual leak checking
 */

static cst_alloc *next_leak(cst_alloc *node) {
	while (node && node->forks != g_forks)
		node = node->next;
	return node;
}

bool cst_has_leaks(void) {
	if (!CST_MEMCHECK)
		return false;
	lock();
	bool leaks = next_leak(g_allocs.newest) != NULL;
	unlock();
	return leaks;
}

void cst_print_leaks(void) {
	if (!cst_has_leaks())
		return;  // Silent if no leaks
	
	size_t total_leaked = 0;
	size_t leak_count = 0;
	
	fprintf(stderr, CST_BRED"💧 %s "CST_GRAY"-"CST_RED" Memory leaks detected"CST_GRAY":"CST_RES"\n", CST_TEST_NAME);
	
	lock();
	for (cst_alloc *a = next_leak(g_allocs.newest); a; a = next_leak(a->next)) {
		fprintf(stderr, CST_GRAY"  - "CST_BRED"%zu bytes "CST_RED"at %s:%d"CST_RES"\n",
				a->size, a->file, a->line);
		total_leaked += a->size;
		leak_count++;
	}
	unlock();
	
	fprintf(stderr, CST_BRED"  Total: %zu bytes in %zu allocation(s)"CST_RES"\n",
			total_leaked, leak_count);
}

void cst_reset_memcheck(void) {
	lock();
	while (g_allocs.newest)
		forget_alloc(g_allocs.newest);
	unlock();
}

/*
 - Check leaks before test exit (called explicitly)
 */

void cst_check_leaks_before_exit(void) {
	if (cst_has_leaks()) {
		cst_print_leaks();
		
		// Clean list to avoid double reports
		cst_reset_memcheck();
		
		cst_set_failed();
		exit(EXIT_FAILURE);  // Force test failure
	}
}

/*
 - Automatic leak report on abnormal exit (fallback)
 */

__attribute__((destructor))
static void cst_report_leaks(void) {
	// This only runs if the process exits without calling cst_check_leaks_before_exit
	cst_print_leaks();
	if (cst_is_on_fork() && cst_has_leaks())
		cst_set_failed();
}
