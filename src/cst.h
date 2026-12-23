#ifndef CST_H
# define CST_H

/* stdout & fprintf */
#include <stdio.h>

/* exit */
#include <stdlib.h>

/* bool type */
#include <stdbool.h>

/* fabsf, fabs & fabsl */
#include <math.h>

#define CST_VERSION "1.0.0"

/* Global variables for configuration */

extern char	*CST_TEST_NAME;

/**
 * @brief Whether to display the default assertion failure details.
 * If `true`, whenever an assertion fails, a default description
 * such as "Got TRUE when expecting FALSE from (function)" is displayed.
 * 
 * Default: `true`
 */
extern bool	CST_SHOW_FAIL_DETAILS;

/**
 * @brief The tip to display if the next assertion fails. This can be
 * used to provide detailed assertion fail descriptions to help
 * the developer fix the issue.
 * 
 * This will reset back to `NULL` once any assertion occurs, no
 * matter if it fails or passes.
 * 
 * Default: `NULL`
 */
extern char	*CST_FAIL_TIP;

extern bool	CST_DO_BACKTRACE;

/**
 * @brief Whether to track allocations. While `false`, new allocations are
 * not tracked and leaks are not reported. Can be changed at any time,
 * allocations made before that are still tracked.
 *
 * Default: `true`, unless CST runs with `-nomem`
 */
extern bool	CST_MEMCHECK;

/*
 - Backtraces
 */

#ifndef CST_MAX_BT
# define CST_MAX_BT 32
#endif

#ifndef CST_PATH_MAX
# define CST_PATH_MAX 1024
#endif

typedef struct cst_frame {
	void *addr;
	char module[CST_PATH_MAX]; // Empty if it's the executable
	unsigned long offset; // On the module
} cst_frame;

void cst_bt_print_current(int skip);

/*
 - Memory checking
 */

void* cst_malloc_impl(size_t size, const char *file, int line);
void* cst_calloc_impl(size_t nmemb, size_t size, const char *file, int line);
void* cst_realloc_impl(void *ptr, size_t size, const char *file, int line);
void cst_free_impl(void *ptr, const char *file, int line);

// Manual leak checking
bool cst_has_leaks(void);
void cst_print_leaks(void);
void cst_reset_memcheck(void);
void cst_check_leaks_before_exit(void);

// Override malloc/free with tracking (unless disabled)
#ifndef CST_NO_MEMCHECK
# define malloc(size) cst_malloc_impl(size, __FILE__, __LINE__)
# define calloc(nmemb, size) cst_calloc_impl(nmemb, size, __FILE__, __LINE__)
# define realloc(ptr, size) cst_realloc_impl(ptr, size, __FILE__, __LINE__)
# define free(ptr) cst_free_impl(ptr, __FILE__, __LINE__)
#endif

/*
 - Test registration
 */

void cst_register_test(const char *category, const char *name, long timeout, void (*func)(void));

#define __CST_STRCAT_IMPL(a,b) a##b
#define __CST_STRCAT(a,b) __CST_STRCAT_IMPL(a,b)

#define __CST_GET_MACRO(_1, _2, _3, NAME, ...) NAME

#define __CST_TEST_IMPL(CAT, NAME, TIMEOUT, ID) \
	static void __CST_STRCAT(__cst_fn_, ID)(void); \
	static void __attribute__((constructor)) \
	__CST_STRCAT(__cst_ctor_, ID)(void) { \
		cst_register_test((CAT), (NAME), (TIMEOUT), __CST_STRCAT(__cst_fn_, ID)); \
	} \
	static void __CST_STRCAT(__cst_fn_, ID)(void)

#define __CST_TEST2(CAT, NAME) \
	__CST_TEST_IMPL((CAT), (NAME), -1, __COUNTER__)

#define __CST_TEST3(CAT, NAME, TIMEOUT) \
	__CST_TEST_IMPL((CAT), (NAME), (TIMEOUT), __COUNTER__)

#define TEST(...) __CST_GET_MACRO(__VA_ARGS__, __CST_TEST3, __CST_TEST2)(__VA_ARGS__)

/*
 - Hooks
 */

void cst_register_before_all(const char *category, void (*func)(void));
void cst_register_before_each(const char *category, void (*func)(void));
void cst_register_after_all(const char *category, void (*func)(void));
void cst_register_after_each(const char *category, void (*func)(void));

#define __CST_HOOK_IMPL(REGISTER, category, id) \
	static void __CST_STRCAT(__cst_fn_, id)(void); \
	static void __attribute__((constructor)) \
	__CST_STRCAT(__cst_ctor_, id)(void) { \
		REGISTER((category), __CST_STRCAT(__cst_fn_, id)); \
	} \
	static void __CST_STRCAT(__cst_fn_, id)(void)

#define CST_BEFORE_ALL(category) __CST_HOOK_IMPL(cst_register_before_all, category, __COUNTER__)
#define CST_BEFORE_EACH(category) __CST_HOOK_IMPL(cst_register_before_each, category, __COUNTER__)
#define CST_AFTER_ALL(category) __CST_HOOK_IMPL(cst_register_after_all, category, __COUNTER__)
#define CST_AFTER_EACH(category) __CST_HOOK_IMPL(cst_register_after_each, category, __COUNTER__)

/*
 - Shared assertion logic
 */

void cst_assert_pass(void);
void cst_assert_fail(void) __attribute__((noreturn));
void cst_print_fail_begin(void);
void cst_print_fail_end(const char *func);

// cleanup runs once the result is decided and any failure has been printed
#define __CST_ASSERT_IMPL(cleanup, expr, func, errmsg) do {\
	if ((expr)) {\
		cleanup;\
		cst_assert_pass();\
	} else {\
		cst_print_fail_begin();\
		if (CST_SHOW_FAIL_DETAILS)\
			errmsg;\
		cst_print_fail_end(#func);\
		cleanup;\
		cst_assert_fail();\
	}\
} while (0)

#define CST_ASSERT(expr, func, errmsg) __CST_ASSERT_IMPL((void) 0, expr, func, errmsg)

#define CST_ASSERT_FREE(ptr, expr, func, errmsg) __CST_ASSERT_IMPL(free((ptr)), expr, func, errmsg)

#define __CST_ASSERT_CMP(type, fmt, expr, op, neg, expected) do {\
	type cst_actual = (expr);\
	type cst_expected = (expected);\
	CST_ASSERT(cst_actual op cst_expected, expr, \
		fprintf(stderr, "Got " fmt " when expecting " neg fmt, cst_actual, cst_expected));\
} while (0)

#define __CST_ASSERT_EQ(type, fmt, expr, expected) __CST_ASSERT_CMP(type, fmt, expr, ==, "", expected)
#define __CST_ASSERT_NE(type, fmt, expr, expected) __CST_ASSERT_CMP(type, fmt, expr, !=, "NOT ", expected)

#define __CST_ASSERT_APPROX(type, fmt, abs, expr, equal, neg, expected, tol) do {\
	type cst_actual = (expr);\
	type cst_expected = (expected);\
	type cst_tol = (tol);\
	/* Infinity minus itself is NaN, so equal values are checked apart */\
	CST_ASSERT((cst_actual == cst_expected || abs(cst_actual - cst_expected) <= cst_tol) == equal, expr, \
		fprintf(stderr, "Got " fmt " when expecting " neg fmt " ± " fmt, cst_actual, cst_expected, cst_tol));\
} while (0)

#define __CST_ASSERT_APPROX_EQ(type, fmt, abs, expr, expected, tol) __CST_ASSERT_APPROX(type, fmt, abs, expr, true, "", expected, tol)
#define __CST_ASSERT_APPROX_NE(type, fmt, abs, expr, expected, tol) __CST_ASSERT_APPROX(type, fmt, abs, expr, false, "NOT ", expected, tol)

/*
 - Utils - Strings
 */

bool cst_str_equals(const char *s1, const char *s2);

// Printing NULL with %s is undefined, compilers may even refuse to build it
#define __CST_STR(str) ((str) != NULL ? (str) : "(null)")

/*
 - Assertions - NULL
 */

#define ASSERT_NULL(expr) CST_ASSERT((expr) == NULL, expr, fprintf(stderr, "Got NOT NULL when expecting NULL"))

#define ASSERT_NOT_NULL(expr) CST_ASSERT((expr) != NULL, expr, fprintf(stderr, "Got NULL when expecting NOT NULL"))

/*
 - Assertions - Bool
 */

/**
 * @brief Asserts that the provided `expr`ession is `true`.
 * If `expr` evaluates to `false`, the test will fail.
 * 
 * @param expr The expression to evaluate (Generally just a function call).
 */
#define ASSERT_TRUE(expr) CST_ASSERT(expr, expr, fprintf(stderr, "Got FALSE when expecting TRUE"))

/**
 * @brief Asserts that the provided `expr`ession is `false`.
 * If `expr` evaluates to `true`, the test will fail.
 * 
 * @param expr The expression to evaluate (Generally just a function call).
 */
#define ASSERT_FALSE(expr) CST_ASSERT(!(expr), expr, fprintf(stderr, "Got TRUE when expecting FALSE"))

/*
 - Assertions - Integers
 */

#define ASSERT_CHAR_EQUALS(expr, expected) __CST_ASSERT_EQ(char, "'%c'", expr, expected)
#define ASSERT_CHAR_NOT_EQUALS(expr, expected) __CST_ASSERT_NE(char, "'%c'", expr, expected)
#define ASSERT_UCHAR_EQUALS(expr, expected) __CST_ASSERT_EQ(unsigned char, "'%u'", expr, expected)
#define ASSERT_UCHAR_NOT_EQUALS(expr, expected) __CST_ASSERT_NE(unsigned char, "'%u'", expr, expected)

#define ASSERT_INT_EQUALS(expr, expected) __CST_ASSERT_EQ(int, "%i", expr, expected)
#define ASSERT_INT_NOT_EQUALS(expr, expected) __CST_ASSERT_NE(int, "%i", expr, expected)
#define ASSERT_UINT_EQUALS(expr, expected) __CST_ASSERT_EQ(unsigned int, "%u", expr, expected)
#define ASSERT_UINT_NOT_EQUALS(expr, expected) __CST_ASSERT_NE(unsigned int, "%u", expr, expected)

#define ASSERT_LONG_EQUALS(expr, expected) __CST_ASSERT_EQ(long, "%ld", expr, expected)
#define ASSERT_LONG_NOT_EQUALS(expr, expected) __CST_ASSERT_NE(long, "%ld", expr, expected)
#define ASSERT_ULONG_EQUALS(expr, expected) __CST_ASSERT_EQ(unsigned long, "%lu", expr, expected)
#define ASSERT_ULONG_NOT_EQUALS(expr, expected) __CST_ASSERT_NE(unsigned long, "%lu", expr, expected)

#define ASSERT_LLONG_EQUALS(expr, expected) __CST_ASSERT_EQ(long long, "%lld", expr, expected)
#define ASSERT_LLONG_NOT_EQUALS(expr, expected) __CST_ASSERT_NE(long long, "%lld", expr, expected)
#define ASSERT_ULLONG_EQUALS(expr, expected) __CST_ASSERT_EQ(unsigned long long, "%llu", expr, expected)
#define ASSERT_ULLONG_NOT_EQUALS(expr, expected) __CST_ASSERT_NE(unsigned long long, "%llu", expr, expected)

#define ASSERT_SHORT_EQUALS(expr, expected) __CST_ASSERT_EQ(short, "%hd", expr, expected)
#define ASSERT_SHORT_NOT_EQUALS(expr, expected) __CST_ASSERT_NE(short, "%hd", expr, expected)
#define ASSERT_USHORT_EQUALS(expr, expected) __CST_ASSERT_EQ(unsigned short, "%hu", expr, expected)
#define ASSERT_USHORT_NOT_EQUALS(expr, expected) __CST_ASSERT_NE(unsigned short, "%hu", expr, expected)

/*
 - Assertions - Float
 */

#define ASSERT_FLOAT_EQUALS_APPROX(expr, expected, tol) __CST_ASSERT_APPROX_EQ(float, "%f", fabsf, expr, expected, tol)

#define ASSERT_FLOAT_EQUALS(expr, expected) ASSERT_FLOAT_EQUALS_APPROX((expr), (expected), 1e-6f)

#define ASSERT_FLOAT_NOT_EQUALS_APPROX(expr, expected, tol) __CST_ASSERT_APPROX_NE(float, "%f", fabsf, expr, expected, tol)

#define ASSERT_FLOAT_NOT_EQUALS(expr, expected) ASSERT_FLOAT_NOT_EQUALS_APPROX((expr), (expected), 1e-6f)

/*
 - Assertions - Double
 */

#define ASSERT_DOUBLE_EQUALS_APPROX(expr, expected, tol) __CST_ASSERT_APPROX_EQ(double, "%lf", fabs, expr, expected, tol)

#define ASSERT_DOUBLE_EQUALS(expr, expected) ASSERT_DOUBLE_EQUALS_APPROX((expr), (expected), 1e-12)

#define ASSERT_DOUBLE_NOT_EQUALS_APPROX(expr, expected, tol) __CST_ASSERT_APPROX_NE(double, "%lf", fabs, expr, expected, tol)

#define ASSERT_DOUBLE_NOT_EQUALS(expr, expected) ASSERT_DOUBLE_NOT_EQUALS_APPROX((expr), (expected), 1e-12)

/*
 - Assertions - Long double
 */

#define ASSERT_LDOUBLE_EQUALS_APPROX(expr, expected, tol) __CST_ASSERT_APPROX_EQ(long double, "%Lf", fabsl, expr, expected, tol)

#define ASSERT_LDOUBLE_EQUALS(expr, expected) ASSERT_LDOUBLE_EQUALS_APPROX((expr), (expected), 1e-15L)

#define ASSERT_LDOUBLE_NOT_EQUALS_APPROX(expr, expected, tol) __CST_ASSERT_APPROX_NE(long double, "%Lf", fabsl, expr, expected, tol)

#define ASSERT_LDOUBLE_NOT_EQUALS(expr, expected) ASSERT_LDOUBLE_NOT_EQUALS_APPROX((expr), (expected), 1e-15L)

/*
 - Assertions - String
 */

#define ASSERT_STR_EQUALS(expr, expected) do {\
	char *cst_actual = (expr);\
	char *cst_expected = (expected);\
	CST_ASSERT(cst_str_equals(cst_actual, cst_expected), expr, fprintf(stderr, "Got \"%s\" when expecting \"%s\"", __CST_STR(cst_actual), __CST_STR(cst_expected)));\
} while (0)

#define ASSERT_STR_EQUALS_FREE(expr, expected) do {\
	char *cst_actual = (expr);\
	char *cst_expected = (expected);\
	bool cst_result = cst_str_equals(cst_actual, cst_expected);\
	CST_ASSERT_FREE(cst_actual, cst_result, expr, fprintf(stderr, "Got \"%s\" when expecting \"%s\"", __CST_STR(cst_actual), __CST_STR(cst_expected)));\
} while (0)

#define ASSERT_STR_NOT_EQUALS(expr, expected) do {\
	char *cst_actual = (expr);\
	char *cst_expected = (expected);\
	CST_ASSERT(!(cst_str_equals(cst_actual, cst_expected)), expr, fprintf(stderr, "Got \"%s\" when expecting NOT \"%s\"", __CST_STR(cst_actual), __CST_STR(cst_expected)));\
} while (0)

#define ASSERT_STR_NOT_EQUALS_FREE(expr, expected) do {\
	char *cst_actual = (expr);\
	char *cst_expected = (expected);\
	bool cst_result = !cst_str_equals(cst_actual, cst_expected);\
	CST_ASSERT_FREE(cst_actual, cst_result, expr, fprintf(stderr, "Got \"%s\" when expecting NOT \"%s\"", __CST_STR(cst_actual), __CST_STR(cst_expected)));\
} while (0)

/*
 - Colors
 */

# define CST_RED		"\033[0;31m"
# define CST_BRED		"\033[1;31m"
# define CST_GREEN		"\033[0;32m"
# define CST_BGREEN		"\033[1;32m"
# define CST_YELLOW		"\033[0;33m"
# define CST_BYELLOW	"\033[1;33m"
# define CST_BLUE		"\033[0;36m"
# define CST_BBLUE		"\033[1;36m"
# define CST_WHITE		"\033[0;37m"
# define CST_BWHITE		"\033[1;37m"
# define CST_GRAY		"\033[0;30m"
# define CST_RES		"\033[0m"

#endif
