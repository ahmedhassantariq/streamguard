// Tiny dependency-free test harness (keeps the core test build offline).
#pragma once

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace mt {

struct Case {
	const char *name;
	std::function<void()> fn;
};

inline std::vector<Case> &registry()
{
	static std::vector<Case> r;
	return r;
}

inline int &failures()
{
	static int f = 0;
	return f;
}

struct Registrar {
	Registrar(const char *n, std::function<void()> f) { registry().push_back({n, std::move(f)}); }
};

inline int runAll()
{
	int failedCases = 0;
	for (auto &c : registry()) {
		const int before = failures();
		c.fn();
		const bool ok = failures() == before;
		std::printf("[%s] %s\n", ok ? " OK " : "FAIL", c.name);
		if (!ok)
			++failedCases;
	}
	std::printf("\n%zu cases, %d failed, %d failed checks\n", registry().size(), failedCases, failures());
	return failedCases == 0 ? 0 : 1;
}

} // namespace mt

#define MT_CAT2(a, b) a##b
#define MT_CAT(a, b) MT_CAT2(a, b)
#define TEST_CASE(name)                                                           \
	static void MT_CAT(mt_case_, __LINE__)();                                     \
	static ::mt::Registrar MT_CAT(mt_reg_, __LINE__)(name, &MT_CAT(mt_case_, __LINE__)); \
	static void MT_CAT(mt_case_, __LINE__)()

#define CHECK(cond)                                                                   \
	do {                                                                              \
		if (!(cond)) {                                                                \
			++::mt::failures();                                                       \
			std::printf("    %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond);   \
		}                                                                             \
	} while (0)

#define CHECK_EQ(a, b)                                                                              \
	do {                                                                                            \
		auto mt_a = (a);                                                                            \
		auto mt_b = (b);                                                                            \
		if (!(mt_a == mt_b)) {                                                                      \
			++::mt::failures();                                                                     \
			std::printf("    %s:%d: CHECK_EQ(%s, %s) failed: %lld vs %lld\n", __FILE__, __LINE__, #a, \
				    #b, static_cast<long long>(mt_a), static_cast<long long>(mt_b));               \
		}                                                                                           \
	} while (0)

// Stop the current case (e.g. after a failed precondition).
#define REQUIRE(cond)    \
	do {                 \
		CHECK(cond);     \
		if (!(cond))     \
			return;      \
	} while (0)
