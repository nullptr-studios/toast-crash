/**
 * @file crash.hpp
 * @author dario
 * @date 14 Sep 2026
 */

#pragma once

#include <toast/types.hpp>

namespace crash {

enum class TestCrash : i32 {
	access_violation = 0,
	vector_range = 1,
	uncaught_exception = 2,
	stack_overflow = 3,
	abort = 4,
};

CRASH_API void triggerTestCrash(TestCrash kind = TestCrash::access_violation) noexcept;

}
