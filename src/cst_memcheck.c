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
static bool g_memcheck_enabled = true;
static int g_forks = 0; // How many forks away from the runner this process is

static cst_alloc **bucket_of(const void *ptr) {
	// Multiplied to spread them, as blocks are often a power of 2 apart
	return &g_buckets[((uint64_t) (uintptr_t) ptr * 0x9E3779B97F4A7C15) >> 48];
}

/*
 - Helpers: Forks
 */

static void on_forked(void) {
	g_forks++;
}

__attribute__((constructor))
static void init_forks(void) {
	pthread_atfork(NULL, NULL, on_forked);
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
	if (!ptr || !g_memcheck_enabled)
		return;
	
	cst_alloc *node = malloc(sizeof(cst_alloc));
	if (!node) {
		fprintf(stderr, CST_BRED"CST: Failed to allocate tracking node\n"CST_RES);
		cst_set_failed();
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
	release_freed(0);
}

/*
 - Public API: Tracked allocations
 */

void* cst_malloc_impl(size_t size, const char *file, int line) {
	void *ptr = malloc(size);
	track_alloc(ptr, size, g_forks, file, line);
	return ptr;
}

void* cst_calloc_impl(size_t nmemb, size_t size, const char *file, int line) {
	void *ptr = calloc(nmemb, size);
	track_alloc(ptr, nmemb * size, g_forks, file, line);
	return ptr;
}

void* cst_realloc_impl(void *ptr, size_t size, const char *file, int line) {
	cst_alloc *node = ptr ? find_alloc(ptr, file, line) : NULL;
	void *new_ptr;

	if (ptr && size == 0) {
		cst_free_impl(ptr, file, line);
		return NULL;
	}
	if (!node) {
		new_ptr = realloc(ptr, size);
		track_alloc(new_ptr, size, g_forks, file, line);
		return new_ptr;
	}
	new_ptr = malloc(size);
	if (!new_ptr)
		return NULL; // The original block is still valid
	memcpy(new_ptr, ptr, node->size < size ? node->size : size);
	track_alloc(new_ptr, size, node->forks, file, line);
	hold_freed(node);
	return new_ptr;
}

void cst_free_impl(void *ptr, const char *file, int line) {
	if (!ptr)
		return;

	cst_alloc *node = find_alloc(ptr, file, line);
	if (node)
		hold_freed(node);
	else
		free(ptr);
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
	return next_leak(g_allocs.newest) != NULL;
}

void cst_print_leaks(void) {
	if (!cst_has_leaks())
		return;  // Silent if no leaks
	
	size_t total_leaked = 0;
	size_t leak_count = 0;
	
	fprintf(stderr, CST_BRED"💧 %s "CST_GRAY"-"CST_RED" Memory leaks detected"CST_GRAY":"CST_RES"\n", CST_TEST_NAME);
	
	for (cst_alloc *a = next_leak(g_allocs.newest); a; a = next_leak(a->next)) {
		fprintf(stderr, CST_GRAY"  - "CST_BRED"%zu bytes "CST_RED"at %s:%d"CST_RES"\n",
				a->size, a->file, a->line);
		total_leaked += a->size;
		leak_count++;
	}
	
	fprintf(stderr, CST_BRED"  Total: %zu bytes in %zu allocation(s)"CST_RES"\n",
			total_leaked, leak_count);
}

void cst_reset_memcheck(void) {
	while (g_allocs.newest)
		forget_alloc(g_allocs.newest);
}

/*
 - Check leaks before test exit (called explicitly)
 */

void cst_check_leaks_before_exit(void) {
	if (!g_memcheck_enabled)
		return;
	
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
	if (g_memcheck_enabled)
		cst_print_leaks();
}
