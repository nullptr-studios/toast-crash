/**
 * @file crash_ffi.h
 * @author dario
 * @date 14 Sep 2026
 */

#pragma once

#include <toast/extensions/extension.hpp>

extern "C" TOAST_EXTENSION_EXPORT void toast_crash_test(int kind) noexcept;
