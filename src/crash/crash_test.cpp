#include "crash.hpp"

#include <array>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <vector>

namespace crash {

namespace {

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4717)
#endif
void overflowStack(volatile u64 depth) {
	std::array<volatile char, 4096> padding {};
	padding[0] = static_cast<char>(depth);
	overflowStack(depth + 1);
	padding[1] = padding[0];
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif

}

void triggerTestCrash(TestCrash kind) noexcept {
	switch (kind) {
		case TestCrash::access_violation: {
			volatile usize address = 0;
			*reinterpret_cast<volatile i32*>(address) = 1;
			break;
		}
		case TestCrash::vector_range: {
			std::vector<i32> empty;
			volatile usize index = 1;
			volatile i32 value = empty[index];
			(void)value;
			break;
		}
		case TestCrash::uncaught_exception: {
			try {
				throw std::runtime_error("crash test: an exception nothing caught");
			} catch (...) { std::terminate(); }
			break;
		}
		case TestCrash::stack_overflow: overflowStack(0); break;
		case TestCrash::abort: std::abort();
	}
}

}
