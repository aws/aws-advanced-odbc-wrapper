// Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef ODBCAPI_GUARD_H_
#define ODBCAPI_GUARD_H_

#include "driver.h"
#include "error.h"
#include "util/logger_wrapper.h"

#include <sql.h>
#include <sqlext.h>

#include <exception>
#include <memory>
#include <type_traits>

// An exception must never cross an extern "C" ODBC entry point (undefined behavior).
// Every SQL* function body runs through GuardedCall, which converts any escaping
// exception into SQL_ERROR and, when the handle is usable, a HY000 diagnostic record.

namespace odbcapi_guard {

template <typename HandleT>
void RecordError(SQLHANDLE handle, const char* message) noexcept {
    try {
        HandleT* typed = static_cast<HandleT*>(handle);
        if (typed != nullptr) {
            typed->err = std::make_unique<ErrInfo>(message, ERR_GENERAL_ERROR);
        }
    } catch (...) {
        // Nothing more can be done; never throw out of the guard.
    }
}

inline void LogException(const char* function, const char* what) noexcept {
    try {
        LOG(ERROR) << function << " caught exception: " << what;
    } catch (...) {
        // Logging must not throw either.
    }
}

template <typename HandleT, typename Fn>
SQLRETURN GuardedCall(const char* function, SQLHANDLE handle, Fn&& fn) noexcept {
    try {
        return fn();
    } catch (const std::exception& e) {
        LogException(function, e.what());
        if constexpr (!std::is_void_v<HandleT>) {
            RecordError<HandleT>(handle, "Internal error: unexpected exception");
        }
    } catch (...) {
        LogException(function, "unknown exception");
        if constexpr (!std::is_void_v<HandleT>) {
            RecordError<HandleT>(handle, "Internal error: unexpected exception");
        }
    }
    return SQL_ERROR;
}

}  // namespace odbcapi_guard

// Usage:
//   return odbcapi_guard::GuardedCall<ENV>("SQLFoo", static_cast<SQLHANDLE>(handle), [&]() -> SQLRETURN { ... });
// HandleT is ENV/DBC/STMT/DESC, or void when there is no handle to attach a diagnostic to.
// This is deliberately a function call and not a macro: the lambda bodies contain
// preprocessor directives (#if UNICODE ...), which are undefined behavior inside macro
// arguments and are rejected by MSVC.

#endif  // ODBCAPI_GUARD_H_
