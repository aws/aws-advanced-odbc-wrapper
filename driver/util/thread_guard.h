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

#ifndef THREAD_GUARD_H_
#define THREAD_GUARD_H_

#include "logger_wrapper.h"

#include <exception>

// An exception leaving a std::thread entry point calls std::terminate, ending the host
// application. Run thread bodies and loop iterations through these helpers instead.

// Runs fn, logging and swallowing any exception. Returns true when fn completed normally.
template <typename Fn>
bool RunGuarded(const char* context, Fn&& fn) noexcept {
    try {
        fn();
        return true;
    } catch (const std::exception& ex) {
        try {
            LOG(ERROR) << context << " encountered error: " << ex.what();
        } catch (...) {  // NOLINT(bugprone-empty-catch): last resort, logging must never throw out of a thread entry point
            // Nothing more can be done.
        }
    } catch (...) {
        try {
            LOG(ERROR) << context << " encountered an unknown error";
        } catch (...) {  // NOLINT(bugprone-empty-catch): last resort, logging must never throw out of a thread entry point
            // Nothing more can be done.
        }
    }
    return false;
}

#endif  // THREAD_GUARD_H_
