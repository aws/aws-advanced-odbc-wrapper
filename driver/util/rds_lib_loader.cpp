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

#include "rds_lib_loader.h"

#include <mutex>

#include "logger_wrapper.h"

namespace {
std::string GetLastModuleLoadError()
{
#ifdef _WIN32
    const DWORD err_code = GetLastError();
#ifdef UNICODE
    // The Unicode driver's messages are UTF-8; FormatMessageA would give the ANSI code page.
    wchar_t err_buffer[512] = {0};
    const DWORD err_len = FormatMessageW(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, err_code, 0,
        err_buffer, sizeof(err_buffer) / sizeof(err_buffer[0]), nullptr);
    return RdsPlatform::LoadErrorMessage(err_code, err_len > 0 ? err_buffer : nullptr);
#else // UNICODE
    char err_buffer[512] = {0};
    const DWORD err_len = FormatMessageA(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, err_code, 0,
        err_buffer, sizeof(err_buffer), nullptr);
    std::string err_msg = err_len > 0 ? std::string(err_buffer, err_len) : "";
    while (!err_msg.empty() && (err_msg.back() == '\n' || err_msg.back() == '\r')) {
        err_msg.pop_back();
    }
    return "error " + std::to_string(err_code) + (err_msg.empty() ? "" : ": " + err_msg);
#endif // UNICODE
#else // _WIN32
    const char* err_msg = dlerror();
    return err_msg ? std::string(err_msg) : "unknown dlopen error";
#endif // _WIN32
}
} // namespace

std::shared_ptr<std::atomic<bool>> RdsLibLoader::GetSharedWidthFlag(const std::string& driver_path)
{
    // One entry per distinct driver path for the life of the process.
    static std::mutex registry_mutex;
    static std::unordered_map<std::string, std::shared_ptr<std::atomic<bool>>> registry;

    const std::lock_guard<std::mutex> lock(registry_mutex);
    auto& flag = registry[driver_path];
    if (!flag) {
        flag = std::make_shared<std::atomic<bool>>(false);
    }
    return flag;
}

RdsLibLoader::RdsLibLoader(std::string library_path)
{
    driver_path_ = std::move(library_path);
    if (!driver_path_.empty()) {
        use_4_bytes_base_driver_ = GetSharedWidthFlag(driver_path_);
    }
    driver_handle_ = RdsPlatform::OpenLibrary(driver_path_);
    if (!driver_handle_) {
        load_error_ = GetLastModuleLoadError();
        LOG(ERROR) << "Failed to load underlying driver module [" << driver_path_ << "]: " << load_error_;
    }
}

RdsLibLoader::~RdsLibLoader()
{
    /*
        Not calling RdsPlatform::CloseLibrary(..),
        let OS cleanup on process termination to prevent incorrect unloading order of loaded library's dependencies
    */
    driver_handle_ = nullptr;
    if (function_cache_) {
        function_cache_->Clear();
        function_cache_ = nullptr;
    }
}

std::string RdsLibLoader::GetDriverPath()
{
    return driver_path_;
}

bool RdsLibLoader::IsLoaded() const
{
    return driver_handle_ != nullptr;
}

std::string RdsLibLoader::GetLoadError()
{
    return load_error_;
}

RdsPlatform::FuncHandle RdsLibLoader::GetFunction(const std::string &func_name)
{
    // Never look up symbols without a loaded module
    // it may pull Driver Manager's function pointer and cause deadlock
    if (!driver_handle_) {
        return nullptr;
    }
    auto* const driver_function = RdsPlatform::FindSymbol(driver_handle_, func_name.c_str());
    if (driver_function) {
        function_cache_->InsertOrAssign(func_name, driver_function);
    }
    return driver_function;
}
