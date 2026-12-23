#define _GNU_SOURCE
#include "cst.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <execinfo.h>
#include <unistd.h>
#include <dlfcn.h>
#include <link.h>

// Tests can load libraries that the runner knows nothing about
static void find_module(cst_frame *frame) {
	frame->module[0] = '\0';
#if __GLIBC_PREREQ(2, 35) // Before it there is no safe way to do this on a signal handler
	struct dl_find_object object;

	if (_dl_find_object(frame->addr, &object) != 0)
		return;
	strncpy(frame->module, object.dlfo_link_map->l_name, CST_PATH_MAX - 1);
	frame->module[CST_PATH_MAX - 1] = '\0';
	frame->offset = (unsigned long) frame->addr - object.dlfo_link_map->l_addr;
#endif
}

// Never inlined, as it counts as one of the frames to skip
__attribute__((noinline))
int cst_bt_capture(cst_frame *frames, int skip, bool crashed) {
	void *addrs[CST_MAX_BT];
	int size = backtrace(addrs, CST_MAX_BT) - skip;

	for (int i = 0; i < size; i++) {
		// Calls return to the next instruction, which may already be another line
		frames[i].addr = (char *) addrs[i + skip] - (i > 0 || !crashed);
		find_module(&frames[i]);
	}
	return size < 0 ? 0 : size;
}

static bool resolve_with_addr2line(const char *binary, unsigned long addr) {
	char cmd[CST_PATH_MAX];
	snprintf(cmd, sizeof(cmd), "addr2line -f -p -e '%s' %lx 2>/dev/null", binary, addr);

	FILE *fp = popen(cmd, "r");
	if (fp == NULL)
		return false;

	char line[CST_PATH_MAX];
	if (fgets(line, sizeof(line), fp) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		char *extra = strstr(line, " (discriminator ");
		if (extra != NULL)
			*extra = '\0';
		fprintf(stderr, "    "CST_RED"%s"CST_RES"\n", line);
		pclose(fp);
		return true;
	}
	pclose(fp);
	return false;
}

static bool print_frame(const cst_frame *frame) {
	void *addr = frame->addr;
	Dl_info info = {0};
	struct link_map *map = NULL;

	if (frame->module[0] != '\0' && resolve_with_addr2line(frame->module, frame->offset))
		return true;

	if (!dladdr1(addr, &info, (void **) &map, RTLD_DL_LINKMAP) || info.dli_fname == NULL || map == NULL) {
		char exep[CST_PATH_MAX];
		ssize_t len = readlink("/proc/self/exe", exep, sizeof(exep) - 1);
		if (len > 0)
			exep[len] = '\0';
		else
			strcpy(exep, "/proc/self/exe");
		return resolve_with_addr2line(exep, (unsigned long) addr);
	}

	// l_addr and not dli_fbase, as they differ on non-PIE executables
	if (resolve_with_addr2line(info.dli_fname, (unsigned long) addr - map->l_addr))
		return true;
	if (info.dli_sname != NULL) {
		fprintf(stderr, CST_RED"    at %s (%p)"CST_RES"\n", info.dli_sname, addr);
		return true;
	}
	return false;
}

void cst_bt_print(const cst_frame *frames, int size) {
	if (size == 0) {
		fprintf(stderr, "  <no backtrace>\n");
		return;
	}
	bool resolved_any = false;
	for (int i = 0; i < size; ++i)
		if (print_frame(&frames[i]))
			resolved_any = true;
	if (!resolved_any) {
		for (int i = 0; i < size; ++i)
			fprintf(stderr, "    %p\n", frames[i].addr);
	}
}

void cst_bt_print_current(int skip) {
	if (!CST_DO_BACKTRACE)
		return ;
	cst_frame frames[CST_MAX_BT];
	int size = cst_bt_capture(frames, skip + 1, false);
	cst_bt_print(frames, size);
}
