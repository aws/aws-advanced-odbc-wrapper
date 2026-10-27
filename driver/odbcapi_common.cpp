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

#include "error.h"
#include "odbcapi_guard.h"
#include "odbcapi_rds_helper.h"
#include "plugin/base_plugin.h"
#include "util/plugin_manager.h"
#include "util/plugin_service.h"
#include "util/rds_lib_loader.h"

// Unicode buffer helpers
#if UNICODE && !defined(_WIN32)
namespace {
void ConvertBoundColBuffersAfterFetch(STMT* stmt) {
    std::vector<BoundColBuffer>& buffers = stmt->bound_col_buffers;
    if (buffers.empty()) {
        return;
    }

    const bool use_4_base = stmt->dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesBaseDriver();
    const bool use_4_app = stmt->dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesUserApp();

    for (BoundColBuffer& buffer : buffers) {
        if (*buffer.local_str_len == SQL_NULL_DATA || *buffer.local_str_len < 0) {
            if (buffer.app_str_len_ptr) {
                *buffer.app_str_len_ptr = *buffer.local_str_len;
            }
            continue;
        }

        SQLTCHAR* local = buffer.local_buf.data();

        // If base driver is 4-byte, convert UTF-32 to UTF-16 in place
        if (use_4_base) {
            const size_t char_count = 1 + (static_cast<size_t>(*buffer.local_str_len) / sizeof(SQLTCHAR) / 2);
            Convert4To2ByteString(true, local, nullptr, char_count);
        }

        // Copy to user's buffer in the expected encoding
        const size_t src_len = UShortStrlen(reinterpret_cast<const uint16_t *>(local));
        const size_t dst_len = use_4_app
            ? static_cast<size_t>(buffer.app_buf_len) / 4
            : static_cast<size_t>(buffer.app_buf_len) / 2;
        if (use_4_app) {
            ConvertUTF16ToUTF32(local, static_cast<SQLTCHAR*>(buffer.app_ptr), src_len, dst_len);
            if (buffer.app_str_len_ptr) {
                *buffer.app_str_len_ptr = static_cast<SQLLEN>(src_len) * 4;
            }
        } else {
            const size_t max_chars = dst_len > 0 ? dst_len - 1 : 0;
            const size_t copy_chars = src_len < max_chars ? src_len : max_chars;
            SQLTCHAR* dst = reinterpret_cast<SQLTCHAR*>(buffer.app_ptr);
            std::memcpy(dst, local, copy_chars * sizeof(SQLTCHAR));
            dst[copy_chars] = '\0';
            if (buffer.app_str_len_ptr) {
                *buffer.app_str_len_ptr = static_cast<SQLLEN>(src_len * sizeof(SQLTCHAR));
            }
        }
    }
}

void ConvertBoundParamBuffersBeforeExecute(STMT* stmt) {
    const DBC* dbc = stmt->dbc;
    const ENV* env = dbc->env;

    // Invalidated (e.g. by a failed failover); nothing to rebind against.
    if (!stmt->wrapped_stmt) {
        return;
    }

    std::vector<BoundParamBuffer>& bindings = stmt->bound_param_buffers;
    if (bindings.empty()) {
        return;
    }

    const bool use_4_base = dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesBaseDriver();
    const bool use_4_app = dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesUserApp();

    for (BoundParamBuffer& buffer : bindings) {
        if (buffer.input_output_type == SQL_PARAM_OUTPUT) {
            continue;
        }

        const SQLLEN app_ind = buffer.app_str_len_ptr ? *buffer.app_str_len_ptr : 0;
        if (app_ind == SQL_NULL_DATA) {
            *buffer.local_str_len = SQL_NULL_DATA;
            continue;
        }
        // Skip as data will be put by SQLPutData
        if (app_ind == SQL_DATA_AT_EXEC
            || app_ind <= SQL_LEN_DATA_AT_EXEC(0)) {
            continue;
        }

        const SQLTCHAR* app_data = static_cast<const SQLTCHAR*>(buffer.app_ptr);

        // Get explicit user length or get length of app_data
        size_t char_count;
        if (app_ind == SQL_NTS || app_ind < 0) {
            char_count = UShortStrlen(reinterpret_cast<const uint16_t*>(app_data), use_4_app);
        } else {
            char_count = static_cast<size_t>(app_ind);
            // app_ind is byte count, divide by app's SQLWCHAR size
            char_count = use_4_app
                ? char_count / 4
                : char_count / 2;
        }

        // Length of the text in UTF-16 units. A 4-byte app is converted first, since supplementary
        // characters take two units, and so that no more than the app's char_count characters are read.
        std::u16string app_utf16;
        size_t utf16_len = char_count;
        if (use_4_app) {
            std::u32string utf32;
            for (size_t i = 0; i < char_count; i++) {
                const char32_t cp = ReadUtf32Char(app_data, i);
                if (cp == 0) {
                    break;
                }
                utf32.push_back(cp);
            }
            app_utf16 = Utf::Utf32ToUtf16(utf32.data(), utf32.size());
            utf16_len = app_utf16.size();
        }

        // Resize local buffer to runtime length of app_data
        const size_t app_data_size = 1 + utf16_len;
        const size_t local_buf_resize = use_4_base
            ? app_data_size * 2
            : app_data_size;
        if (local_buf_resize > buffer.local_buf.size()) {
            buffer.local_buf.resize(local_buf_resize, 0);
        }

        if (use_4_app) {
            // User app UTF32 -> local buffer UTF16
            std::copy(app_utf16.begin(), app_utf16.end(), buffer.local_buf.begin());
            buffer.local_buf[utf16_len] = 0;
        } else {
            // Copy as-is
            const size_t src_len = char_count;
            const size_t max_copy = static_cast<size_t>(buffer.local_buf.size());
            const size_t copy_len = src_len < max_copy ? src_len : max_copy;
            std::memcpy(buffer.local_buf.data(), app_data, copy_len * sizeof(SQLTCHAR));
            buffer.local_buf[copy_len] = 0;
        }

        if (use_4_base) {
            // Expand to UTF32 if needed
            ExpandUTF16ToUTF32InPlace(buffer.local_buf.data(), app_data_size, buffer.local_buf.size());
        }

        *buffer.local_str_len = SQL_NTS;

        // Rebind parameter
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLBindParameter>(
            env->driver_lib_loader, RdsFuncNames::BindParameter, stmt->wrapped_stmt,
            buffer.param_number, buffer.input_output_type, buffer.value_type, buffer.param_type, buffer.column_size,
            buffer.decimal_digits, buffer.local_buf.data(), buffer.app_buf_len, buffer.local_str_len.get()
        );
    }
}

void ConvertBoundParamBuffersAfterExecute(STMT* stmt) {
    std::vector<BoundParamBuffer>& bindings = stmt->bound_param_buffers;
    if (bindings.empty()) {
        return;
    }

    const bool use_4_base = stmt->dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesBaseDriver();
    const bool use_4_app = stmt->dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesUserApp();

    for (BoundParamBuffer& param : bindings) {
        if (param.input_output_type == SQL_PARAM_INPUT) {
            continue;
        }

        if (*param.local_str_len == SQL_NULL_DATA || *param.local_str_len < 0) {
            if (param.app_str_len_ptr) {
                *param.app_str_len_ptr = *param.local_str_len;
            }
            continue;
        }

        SQLTCHAR* local = param.local_buf.data();

        // If base driver is 4-byte, convert UTF-32 to UTF-16 in place
        if (use_4_base) {
            const size_t char_count = 1 + (static_cast<size_t>(*param.local_str_len) / sizeof(SQLTCHAR) / 2);
            Convert4To2ByteString(true, local, nullptr, char_count);
        }

        // Copy to user's buffer in the expected encoding
        const size_t src_len = UShortStrlen(reinterpret_cast<const uint16_t*>(local));
        const size_t dst_len = use_4_app
            ? static_cast<size_t>(param.app_buf_len) / 4
            : static_cast<size_t>(param.app_buf_len) / 2;
        if (use_4_app) {
            ConvertUTF16ToUTF32(local, static_cast<SQLTCHAR*>(param.app_ptr), src_len, dst_len);
            if (param.app_str_len_ptr) {
                *param.app_str_len_ptr = static_cast<SQLLEN>(src_len) * 4;
            }
        } else {
            const size_t max_chars = dst_len > 0 ? dst_len - 1 : 0;
            const size_t copy_chars = src_len < max_chars ? src_len : max_chars;
            SQLTCHAR* dst = static_cast<SQLTCHAR*>(param.app_ptr);
            std::memcpy(dst, local, copy_chars * sizeof(SQLTCHAR));
            dst[copy_chars] = '\0';
            if (param.app_str_len_ptr) {
                *param.app_str_len_ptr = static_cast<SQLLEN>(src_len) * 2;
            }
        }
    }
}
} // namespace
#endif

namespace {
// Only the application's calls clear the environment's record; the wrapper also allocates its own connections on it
void ClearEnvError(SQLHENV environment_handle) {
    if (HasEnvAccess<ENV>(environment_handle)) {
        ENV* env = static_cast<ENV*>(environment_handle);
        const std::lock_guard<std::recursive_mutex> lock_guard(env->lock);
        ClearError(env);
    }
}
} // namespace

// Common ODBC Functions
SQLRETURN SQL_API SQLAllocConnect(
    SQLHENV        EnvironmentHandle,
    SQLHDBC *      ConnectionHandle)
{
    return OdbcApiGuard::GuardedCall<ENV>("SQLAllocConnect", static_cast<SQLHANDLE>(EnvironmentHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLAllocConnect";
        ClearEnvError(EnvironmentHandle);
        return RDS_AllocDbc(EnvironmentHandle, ConnectionHandle);
    });
}

SQLRETURN SQL_API SQLAllocEnv(
    SQLHENV *      EnvironmentHandle)
{
    return OdbcApiGuard::GuardedCall<void>("SQLAllocEnv", static_cast<SQLHANDLE>(nullptr), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLAllocEnv";
        return RDS_AllocEnv(EnvironmentHandle);
    });
}

SQLRETURN SQL_API SQLAllocHandle(
    SQLSMALLINT    HandleType,
    SQLHANDLE      InputHandle,
    SQLHANDLE *    OutputHandlePtr)
{
    // The diagnostic belongs on the parent (input) handle. An ENV has no parent, and unknown types get none.
    SQLSMALLINT diag_handle_type = 0;
    if (HandleType == SQL_HANDLE_DBC) {
        diag_handle_type = SQL_HANDLE_ENV;
    } else if (HandleType == SQL_HANDLE_STMT || HandleType == SQL_HANDLE_DESC) {
        diag_handle_type = SQL_HANDLE_DBC;
    }
    return OdbcApiGuard::GuardedCallByType("SQLAllocHandle", diag_handle_type, InputHandle, [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLAllocHandle";
        SQLRETURN ret = SQL_ERROR;
        switch (HandleType) {
            case SQL_HANDLE_ENV:
                ret = RDS_AllocEnv(OutputHandlePtr);
                break;
            case SQL_HANDLE_DBC:
                ClearEnvError(InputHandle);
                ret = RDS_AllocDbc(InputHandle, OutputHandlePtr);
                break;
            case SQL_HANDLE_STMT:
                ret = RDS_AllocStmt(InputHandle, OutputHandlePtr);
                break;
            case SQL_HANDLE_DESC:
                ret = RDS_AllocDesc(InputHandle, OutputHandlePtr);
                break;
            default:
                ret = SQL_INVALID_HANDLE;
        }
        return ret;
    });
}

SQLRETURN SQL_API SQLAllocStmt(
    SQLHDBC        ConnectionHandle,
    SQLHSTMT *     StatementHandle)
{
    return OdbcApiGuard::GuardedCall<DBC>("SQLAllocStmt", static_cast<SQLHANDLE>(ConnectionHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLAllocStmt";
        return RDS_AllocStmt(ConnectionHandle, StatementHandle);
    });
}

SQLRETURN SQL_API SQLBindCol(
    SQLHSTMT       StatementHandle,
    SQLUSMALLINT   ColumnNumber,
    SQLSMALLINT    TargetType,
    SQLPOINTER     TargetValuePtr,
    SQLLEN         BufferLength,
    SQLLEN *       StrLen_or_IndPtr)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLBindCol", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLBindCol";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);
        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }

        #if UNICODE && !defined(_WIN32)
        {
            const bool use_4_base = dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesBaseDriver();
            const bool use_4_app = dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesUserApp();

            std::vector<BoundColBuffer>& bindings = stmt->bound_col_buffers;
            if (TargetValuePtr == nullptr) {
                // Unbind single column
                bindings.erase(
                    std::remove_if(bindings.begin(), bindings.end(),
                        [ColumnNumber](const BoundColBuffer &b) { return b.column_number == ColumnNumber; }),
                    bindings.end());
            } else if ((use_4_base || use_4_app) && TargetType == SQL_C_TCHAR && BufferLength > 0) {
                bindings.erase(
                    std::remove_if(bindings.begin(), bindings.end(),
                        [ColumnNumber](const BoundColBuffer &b) { return b.column_number == ColumnNumber; }),
                    bindings.end());

                const size_t local_buf_size = use_4_base
                    ? static_cast<size_t>(BufferLength) * 2
                    : static_cast<size_t>(BufferLength);

                BoundColBuffer new_buffer;
                new_buffer.column_number = ColumnNumber;
                new_buffer.app_ptr = TargetValuePtr;
                new_buffer.app_buf_len = BufferLength;
                new_buffer.app_str_len_ptr = StrLen_or_IndPtr;
                new_buffer.local_buf.resize(local_buf_size, 0);
                bindings.push_back(std::move(new_buffer));

                BoundColBuffer& ref = bindings.back();
                const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLBindCol>(env->driver_lib_loader, RdsFuncNames::BindCol,
                    stmt->wrapped_stmt, ColumnNumber, TargetType, ref.local_buf.data(),
                    BufferLength, ref.local_str_len.get()
                );
                return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
            }
        }
        #endif

        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLBindCol>(env->driver_lib_loader, RdsFuncNames::BindCol,
            stmt->wrapped_stmt, ColumnNumber, TargetType, TargetValuePtr, BufferLength, StrLen_or_IndPtr
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLBindParameter(
    SQLHSTMT       StatementHandle,
    SQLUSMALLINT   ParameterNumber,
    SQLSMALLINT    InputOutputType,
    SQLSMALLINT    ValueType,
    SQLSMALLINT    ParameterType,
    SQLULEN        ColumnSize,
    SQLSMALLINT    DecimalDigits,
    SQLPOINTER     ParameterValuePtr,
    SQLLEN         BufferLength,
    SQLLEN *       StrLen_or_IndPtr)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLBindParameter", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLBindParameter";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);
        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }

        #if UNICODE && !defined(_WIN32)
        {
            const bool use_4_base = dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesBaseDriver();
            const bool use_4_app = dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesUserApp();

            std::vector<BoundParamBuffer>& bindings = stmt->bound_param_buffers;
            if ((use_4_base || use_4_app) && ValueType == SQL_C_TCHAR) {
                bindings.erase(
                    std::remove_if(bindings.begin(), bindings.end(),
                        [ParameterNumber](const BoundParamBuffer& b) { return b.param_number == ParameterNumber; }),
                    bindings.end());

                // Data to be handled at execute runtime
                const bool is_data_at_exec = (StrLen_or_IndPtr != nullptr) &&
                    (
                        *StrLen_or_IndPtr == SQL_DATA_AT_EXEC
                        || *StrLen_or_IndPtr <= SQL_LEN_DATA_AT_EXEC(0)
                    );

                BoundParamBuffer new_buffer;
                new_buffer.param_number = ParameterNumber;
                new_buffer.input_output_type = InputOutputType;
                new_buffer.value_type = ValueType;
                new_buffer.param_type = ParameterType;
                new_buffer.column_size = ColumnSize;
                new_buffer.decimal_digits = DecimalDigits;
                new_buffer.app_ptr = ParameterValuePtr;
                new_buffer.app_buf_len = BufferLength;
                new_buffer.app_str_len_ptr = StrLen_or_IndPtr;

                // Get explicit user length or get length of app_data
                const SQLLEN app_ind = new_buffer.app_str_len_ptr ? *new_buffer.app_str_len_ptr : 0;
                size_t char_count = 0;
                if (app_ind == SQL_NTS) {
                    char_count = UShortStrlen(reinterpret_cast<const uint16_t*>(new_buffer.app_ptr), use_4_app);
                } else {
                    char_count = static_cast<size_t>(app_ind);
                    // app_ind is byte count, divide by app's SQLWCHAR size
                    char_count = use_4_app
                        ? char_count / 4
                        : char_count / 2;
                }
                const size_t str_len_bytes = use_4_base
                    ? char_count * 4
                    : char_count * 2;

                if (ParameterValuePtr != nullptr && BufferLength > 0 && !is_data_at_exec) {
                    // Create a buffer if the input size was set
                    const size_t local_buf_size = use_4_base
                        ? static_cast<size_t>(BufferLength) * 2
                        : static_cast<size_t>(BufferLength);
                    new_buffer.local_buf.resize(1 + local_buf_size, 0);
                    *new_buffer.local_str_len = static_cast<SQLLEN>(str_len_bytes);
                } else if (!is_data_at_exec) {
                    // Pass null data to underlying if user did not pass data at exec
                    const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLBindParameter>(
                        env->driver_lib_loader, RdsFuncNames::BindParameter, stmt->wrapped_stmt,
                        ParameterNumber, InputOutputType, ValueType, ParameterType, ColumnSize,
                        DecimalDigits, ParameterValuePtr, BufferLength, StrLen_or_IndPtr
                    );
                    return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
                }

                bindings.push_back(std::move(new_buffer));
                BoundParamBuffer& ref = bindings.back(); // Get stored reference instead of local stack reference

                // If data_at_exec, pass original pointer
                // so the driver can return token location properly
                SQLPOINTER bind_ptr = is_data_at_exec
                    ? ParameterValuePtr
                    : ref.local_buf.data();
                const SQLLEN bind_len = is_data_at_exec
                    ? BufferLength
                    : static_cast<SQLLEN>(ref.local_buf.size() * sizeof(SQLTCHAR));
                SQLLEN* bind_itr = is_data_at_exec
                    ? StrLen_or_IndPtr
                    : ref.local_str_len.get();

                const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLBindParameter>(
                    env->driver_lib_loader, RdsFuncNames::BindParameter, stmt->wrapped_stmt,
                    ParameterNumber, InputOutputType, ValueType, ParameterType, ColumnSize,
                    DecimalDigits, bind_ptr, bind_len, bind_itr
                );
                return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
            }
        }
        #endif

        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLBindParameter>(env->driver_lib_loader, RdsFuncNames::BindParameter,
            stmt->wrapped_stmt, ParameterNumber, InputOutputType, ValueType, ParameterType, ColumnSize, DecimalDigits, ParameterValuePtr, BufferLength, StrLen_or_IndPtr
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLBulkOperations(
    SQLHSTMT       StatementHandle,
    SQLSMALLINT    Operation)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLBulkOperations", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLBulkOperations";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLBulkOperations>(env->driver_lib_loader, RdsFuncNames::BulkOperations,
            stmt->wrapped_stmt, Operation
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLCancel(
    SQLHSTMT       StatementHandle)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLCancel", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLCancel";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLCancel>(env->driver_lib_loader, RdsFuncNames::Cancel,
            stmt->wrapped_stmt
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLCancelHandle(
    SQLSMALLINT    HandleType,
    SQLHANDLE      Handle)
{
    return OdbcApiGuard::GuardedCallByType("SQLCancelHandle", HandleType, Handle, [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLCancelHandle";
        DESC* desc;
        STMT* stmt;
        DBC* dbc;
        ENV* env;
        RdsLibResult res;
        SQLRETURN ret = SQL_ERROR;
        switch (HandleType) {
            case SQL_HANDLE_STMT:
                if (!HasEnvAccess<STMT>(Handle)) {
                    return SQL_INVALID_HANDLE;
                }
                {
                    stmt = static_cast<STMT*>(Handle);
                    dbc = stmt->dbc;
                    env = dbc->env;

                    const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);

                    if (!HasWrappedHandle(stmt)) {
                        return SQL_INVALID_HANDLE;
                    }
                    res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLCancel>(env->driver_lib_loader, RdsFuncNames::Cancel,
                        stmt->wrapped_stmt
                    );
                    ret = RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
                }
                break;
            case SQL_HANDLE_ENV:
            {
                if (!HasEnvAccess<ENV>(Handle)) {
                    return SQL_INVALID_HANDLE;
                }
                env = static_cast<ENV*>(Handle);
                const std::lock_guard<std::recursive_mutex> lock_guard(env->lock);
                LOG(ERROR) << "Unsupported SQL API - SQLCancelHandle ENV";
                ClearError(env);
                env->err = std::make_unique<ErrInfo>("SQLCancelHandle ENV - API Unsupported", ERR_OPTIONAL_FEATURE_NOT_IMPLEMENTED);
                RDS_NOT_IMPLEMENTED;
            }
            case SQL_HANDLE_DBC:
            {
                if (!HasEnvAccess<DBC>(Handle)) {
                    return SQL_INVALID_HANDLE;
                }
                dbc = static_cast<DBC*>(Handle);
                const std::lock_guard<std::recursive_mutex> lock_guard(dbc->lock);
                LOG(ERROR) << "Unsupported SQL API - SQLCancelHandle DBC";
                ClearError(dbc);
                dbc->err = std::make_unique<ErrInfo>("SQLCancelHandle DBC - API Unsupported", ERR_OPTIONAL_FEATURE_NOT_IMPLEMENTED);
                RDS_NOT_IMPLEMENTED;
            }
            case SQL_HANDLE_DESC:
            {
                if (!HasEnvAccess<DESC>(Handle)) {
                    return SQL_INVALID_HANDLE;
                }
                desc = static_cast<DESC*>(Handle);
                const std::lock_guard<std::recursive_mutex> lock_guard(desc->lock);
                LOG(ERROR) << "Unsupported SQL API - SQLCancelHandle DESC";
                ClearError(desc);
                desc->err = std::make_unique<ErrInfo>("SQLCancelHandle DESC - API Unsupported", ERR_OPTIONAL_FEATURE_NOT_IMPLEMENTED);
                RDS_NOT_IMPLEMENTED;
            }
            default:
                // TODO - Set Error
                ret = SQL_INVALID_HANDLE;
                break;
        }

        return ret;
    });
}

SQLRETURN SQL_API SQLCloseCursor(
    SQLHSTMT       StatementHandle)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLCloseCursor", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLCloseCursor";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;
        SQLRETURN ret = SQL_SUCCESS;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);

        if (stmt->wrapped_stmt) {
            const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLCloseCursor>(env->driver_lib_loader, RdsFuncNames::CloseCursor,
                stmt->wrapped_stmt
            );
            ret = RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
        }

        return ret;
    });
}

// TODO Maybe - Impl SQLCompleteAsync
// Both PostgreSQL AND MySQL do NOT implement this
SQLRETURN SQL_API SQLCompleteAsync(
    SQLSMALLINT   HandleType,
    SQLHANDLE     Handle,
    RETCODE *     AsyncRetCodePtr)
{
    return OdbcApiGuard::GuardedCallByType("SQLCompleteAsync", HandleType, Handle, [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLCompleteAsync";
        switch (HandleType) {
            case SQL_HANDLE_DBC:
            {
                if (!HasEnvAccess<DBC>(Handle)) {
                    return SQL_INVALID_HANDLE;
                }
                DBC* dbc = static_cast<DBC*>(Handle);
                const std::lock_guard<std::recursive_mutex> lock_guard(dbc->lock);
                LOG(ERROR) << "Unsupported SQL API - SQLCompleteAsync DBC";
                ClearError(dbc);
                dbc->err = std::make_unique<ErrInfo>("SQLCompleteAsync DBC - API Unsupported", ERR_OPTIONAL_FEATURE_NOT_IMPLEMENTED);
                break;
            }

            case SQL_HANDLE_STMT:
            {
                if (!HasEnvAccess<STMT>(Handle)) {
                    return SQL_INVALID_HANDLE;
                }
                STMT* stmt = static_cast<STMT*>(Handle);
                const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
                LOG(ERROR) << "Unsupported SQL API - SQLCompleteAsync STMT";
                ClearError(stmt);
                stmt->err = std::make_unique<ErrInfo>("SQLCompleteAsync STMT - API Unsupported", ERR_OPTIONAL_FEATURE_NOT_IMPLEMENTED);
                break;
            }
            default:
                return SQL_INVALID_HANDLE;
        }
        RDS_NOT_IMPLEMENTED;
    });
}

SQLRETURN SQL_API SQLCopyDesc(
    SQLHDESC       SourceDescHandle,
    SQLHDESC       TargetDescHandle)
{
    return OdbcApiGuard::GuardedCall<DESC>("SQLCopyDesc", static_cast<SQLHANDLE>(SourceDescHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLCopyDesc";
        if (!HasEnvAccess<DESC>(SourceDescHandle)) {
            return SQL_INVALID_HANDLE;
        }
        DESC* src_desc = static_cast<DESC*>(SourceDescHandle);
        if (!HasWrappedHandle(src_desc)) {
            return SQL_INVALID_HANDLE;
        }

        // The target must be an already-allocated application descriptor.
        DESC* dst_desc = static_cast<DESC*>(TargetDescHandle);
        if (!HasWrappedHandle(dst_desc)) {
            return SQL_INVALID_HANDLE;
        }
        DBC* src_dbc = src_desc->dbc;
        const ENV* src_env = src_dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard_src(src_desc->lock);
        const std::lock_guard<std::recursive_mutex> lock_guard_dst(dst_desc->lock);

        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLCopyDesc>(src_env->driver_lib_loader, RdsFuncNames::CopyDesc,
            src_desc->wrapped_desc, dst_desc->wrapped_desc
        );
        const SQLRETURN ret = RDS_ProcessLibRes(SQL_HANDLE_DESC, dst_desc, res);

        // Move to use new DBC
        if (dst_desc->dbc) {
            dst_desc->dbc->desc_list.remove(dst_desc);
        }
        src_dbc->desc_list.emplace_back(dst_desc);
        dst_desc->dbc = src_desc->dbc;

        return ret;
    });
}

SQLRETURN SQL_API SQLDescribeParam(
    SQLHSTMT      StatementHandle,
    SQLUSMALLINT  ParameterNumber,
    SQLSMALLINT * DataTypePtr,
    SQLULEN *     ParameterSizePtr,
    SQLSMALLINT * DecimalDigitsPtr,
    SQLSMALLINT * NullablePtr)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLDescribeParam", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLDescribeParam";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLDescribeParam>(env->driver_lib_loader, RdsFuncNames::DescribeParam,
            stmt->wrapped_stmt, ParameterNumber, DataTypePtr, ParameterSizePtr, DecimalDigitsPtr, NullablePtr
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLDisconnect(
    SQLHDBC        ConnectionHandle)
{
    return OdbcApiGuard::GuardedCall<DBC>("SQLDisconnect", static_cast<SQLHANDLE>(ConnectionHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLDisconnect";
        SQLRETURN ret = SQL_ERROR;
        if (!HasEnvAccess<DBC>(ConnectionHandle)) {
            return SQL_INVALID_HANDLE;
        }
        DBC* dbc = static_cast<DBC*>(ConnectionHandle);
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(dbc->lock);
        ClearError(dbc);

        // Cleanup tracked statements
        const std::list<STMT*> stmt_list = dbc->stmt_list;
        for (STMT* stmt : stmt_list) {
            RDS_FreeStmt(stmt, SQL_DROP);
        }
        dbc->stmt_list.clear();

        // Clean up plugin internal connections before disconnecting main handle
        if (const std::shared_ptr<PluginManager> plugin_manager = dbc->service_container->GetPluginManager()) {
            plugin_manager->ReleaseResources();
        }

        // Break circular reference: PluginService -> HostListProvider -> Monitor -> PluginService
        // This ensures the topology monitor is stopped and cleaned up before the DBC is freed.
        if (const std::shared_ptr<PluginService> plugin_service = dbc->service_container->GetPluginService()) {
            plugin_service->ReleaseHostListProvider();
        }

        if (!HasWrappedHandle(dbc)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLDisconnect>(env->driver_lib_loader, RdsFuncNames::Disconnect,
            dbc->wrapped_dbc
        );
        ret = RDS_ProcessLibRes(SQL_HANDLE_DBC, dbc, res);
        if (SQL_SUCCEEDED(ret)) {
            dbc->conn_status = CONN_NOT_CONNECTED;
        }
        return ret;
    });
}

SQLRETURN SQL_API SQLEndTran(
    SQLSMALLINT    HandleType,
    SQLHANDLE      Handle,
    SQLSMALLINT    CompletionType)
{
    return OdbcApiGuard::GuardedCallByType("SQLEndTran", HandleType, Handle, [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLEndTran";
        return RDS_SQLEndTran(HandleType, Handle, CompletionType);
    });
}

SQLRETURN SQL_API SQLExecute(
    SQLHSTMT       StatementHandle)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLExecute", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLExecute";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        DBC* dbc = stmt->dbc;

        // Lock DBC to prevent connection swap race condition
        const std::lock_guard<std::recursive_mutex> lock_guard_dbc(dbc->lock);
        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);

        SQLRETURN rc = SQL_ERROR;
        if (const std::shared_ptr<PluginManager> plugin_manager = dbc->service_container->GetPluginManager()) {
            #if UNICODE && !defined(_WIN32)
                ConvertBoundParamBuffersBeforeExecute(stmt);
            #endif
            rc = plugin_manager->Execute(StatementHandle);
        } else {
            LOG(ERROR) << "Cannot execute without an open connection";
            stmt->err = std::make_unique<ErrInfo>("SQLExecute - Connection not open", ERR_CONNECTION_NOT_OPEN);
        }

    #if UNICODE && !defined(_WIN32)
        if (SQL_SUCCEEDED(rc)) {
            ConvertBoundParamBuffersAfterExecute(stmt);
        }
    #endif

        return rc;
    });
}

SQLRETURN SQL_API SQLExtendedFetch(
    SQLHSTMT       StatementHandle,
    SQLUSMALLINT   FetchOrientation,
    SQLLEN         FetchOffset,
    SQLULEN *      RowCountPtr,
    SQLUSMALLINT * RowStatusArray)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLExtendedFetch", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLExtendedFetch";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLExtendedFetch>(env->driver_lib_loader, RdsFuncNames::ExtendedFetch,
            stmt->wrapped_stmt, FetchOrientation, FetchOffset, RowCountPtr, RowStatusArray
        );

    #if UNICODE && !defined(_WIN32)
        if (SQL_SUCCEEDED(res.fn_result)) {
            ConvertBoundColBuffersAfterFetch(stmt);
        }
    #endif

        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLFetch(
    SQLHSTMT        StatementHandle)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLFetch", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLFetch";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLFetch>(env->driver_lib_loader, RdsFuncNames::Fetch,
            stmt->wrapped_stmt
        );

    #if UNICODE && !defined(_WIN32)
        if (SQL_SUCCEEDED(res.fn_result)) {
            ConvertBoundColBuffersAfterFetch(stmt);
        }
    #endif

        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLFetchScroll(
    SQLHSTMT       StatementHandle,
    SQLSMALLINT    FetchOrientation,
    SQLLEN         FetchOffset)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLFetchScroll", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLFetchScroll";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLFetchScroll>(env->driver_lib_loader, RdsFuncNames::FetchScroll,
            stmt->wrapped_stmt, FetchOrientation, FetchOffset
        );

    #if UNICODE && !defined(_WIN32)
        if (SQL_SUCCEEDED(res.fn_result)) {
            ConvertBoundColBuffersAfterFetch(stmt);
        }
    #endif

        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLFreeConnect(
    SQLHDBC        ConnectionHandle)
{
    return OdbcApiGuard::GuardedCall<DBC>("SQLFreeConnect", static_cast<SQLHANDLE>(ConnectionHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLFreeConnect";
        return RDS_FreeConnect(ConnectionHandle);
    });
}

SQLRETURN SQL_API SQLFreeEnv(
    SQLHENV        EnvironmentHandle)
{
    return OdbcApiGuard::GuardedCall<ENV>("SQLFreeEnv", static_cast<SQLHANDLE>(EnvironmentHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLFreeEnv";
        return RDS_FreeEnv(EnvironmentHandle);
    });
}

SQLRETURN SQL_API SQLFreeHandle(
    SQLSMALLINT    HandleType,
    SQLHANDLE      Handle)
{
    // Safe to record on the handle: each RDS_Free* helper deletes it as its last step,
    // so an exception can only escape while the handle is still alive.
    return OdbcApiGuard::GuardedCallByType("SQLFreeHandle", HandleType, Handle, [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLFreeHandle";
        SQLRETURN ret = SQL_ERROR;
        switch (HandleType) {
            case SQL_HANDLE_DBC:
                ret = RDS_FreeConnect(Handle);
                break;
            case SQL_HANDLE_DESC:
                ret = RDS_FreeDesc(Handle);
                break;
            case SQL_HANDLE_ENV:
                ret = RDS_FreeEnv(Handle);
                break;
            case SQL_HANDLE_STMT:
                ret = RDS_FreeStmt(Handle, SQL_DROP);
                break;
            default:
                ret = SQL_ERROR;
        }

        return ret;
    });
}

SQLRETURN SQL_API SQLFreeStmt(
    SQLHSTMT       StatementHandle,
    SQLUSMALLINT   Option)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLFreeStmt", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLFreeStmt";
        return RDS_FreeStmt(StatementHandle, Option);
    });
}

SQLRETURN SQL_API SQLGetData(
    SQLHSTMT      StatementHandle,
    SQLUSMALLINT  Col_or_Param_Num,
    SQLSMALLINT   TargetType,
    SQLPOINTER    TargetValuePtr,
    SQLLEN        BufferLength,
    SQLLEN *      StrLen_or_IndPtr)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLGetData", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLGetData";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);
        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }

    #if UNICODE
        RdsLibResult res;
        const bool use_4_app = dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesUserApp();
        const bool use_4_base = dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesBaseDriver();

        if ((use_4_app || use_4_base) && TargetType == SQL_C_TCHAR) {
            std::vector<SQLTCHAR> buffer(static_cast<size_t>(BufferLength) * 2, 0);

            res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLGetData>(env->driver_lib_loader, RdsFuncNames::GetData,
                stmt->wrapped_stmt, Col_or_Param_Num, TargetType, buffer.data(), BufferLength, StrLen_or_IndPtr
            );

            if (SQL_SUCCEEDED(res.fn_result) && StrLen_or_IndPtr && *StrLen_or_IndPtr != SQL_NULL_DATA) {
                SQLTCHAR* dst = reinterpret_cast<SQLTCHAR*>(TargetValuePtr);

                if (use_4_base) {
                    Convert4To2ByteString(true, buffer.data(), nullptr, buffer.size());
                }

                const size_t src_len = UShortStrlen(reinterpret_cast<const uint16_t*>(buffer.data()));
                const size_t dst_len = static_cast<size_t>(BufferLength) / sizeof(SQLTCHAR);
                if (dst && dst_len > 0) {
                    if (use_4_app) {
                        ConvertUTF16ToUTF32(buffer.data(), dst, src_len, dst_len);
                    } else {
                        const size_t copy_len = src_len < dst_len ? src_len : dst_len - 1;
                        std::memcpy(dst, buffer.data(), copy_len * sizeof(SQLTCHAR));
                        dst[copy_len] = 0;
                    }
                }
            }
        } else {
            res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLGetData>(env->driver_lib_loader, RdsFuncNames::GetData,
                stmt->wrapped_stmt, Col_or_Param_Num, TargetType, TargetValuePtr, BufferLength, StrLen_or_IndPtr
            );
        }
    #else
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLGetData>(env->driver_lib_loader, RdsFuncNames::GetData,
            stmt->wrapped_stmt, Col_or_Param_Num, TargetType, TargetValuePtr, BufferLength, StrLen_or_IndPtr
        );
    #endif

        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLGetEnvAttr(
    SQLHENV        EnvironmentHandle,
    SQLINTEGER     Attribute,
    SQLPOINTER     ValuePtr,
    SQLINTEGER     BufferLength,
    SQLINTEGER *   StringLengthPtr)
{
    return OdbcApiGuard::GuardedCall<ENV>("SQLGetEnvAttr", static_cast<SQLHANDLE>(EnvironmentHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLGetEnvAttr";
        if (!HasEnvAccess<ENV>(EnvironmentHandle)) {
            return SQL_INVALID_HANDLE;
        }
        ENV* env = static_cast<ENV*>(EnvironmentHandle);

        const std::lock_guard<std::recursive_mutex> lock_guard(env->lock);

        if (env->attr_map.contains(Attribute)) {
            const std::pair<SQLPOINTER, SQLINTEGER> value_pair = env->attr_map.at(Attribute);
            if (value_pair.second == sizeof(SQLSMALLINT)) {
                *(static_cast<SQLUSMALLINT*>(ValuePtr)) = static_cast<SQLUSMALLINT>(reinterpret_cast<uintptr_t>(value_pair.first));
            } else if (value_pair.second == sizeof(SQLUINTEGER) || value_pair.second == 0) {
                *(static_cast<SQLUINTEGER*>(ValuePtr)) = static_cast<SQLUINTEGER>(reinterpret_cast<uintptr_t>(value_pair.first));
            } else {
                snprintf(static_cast<char*>(ValuePtr), static_cast<size_t>(BufferLength), "%s", static_cast<char*>(value_pair.first));
                if (value_pair.second >= BufferLength) {
                    return SQL_SUCCESS_WITH_INFO;
                }
            }
            return SQL_SUCCESS;
        }
        return SQL_ERROR;
    });
}

/*
    TODO - NOT YET IMPLEMENTED
    HARDCODED TO RETURN TRUE / ASSUMES ALL FUNCTIONS IMPLEMENTED
*/
// TODO - Impl SQLGetFunctions
SQLRETURN SQL_API SQLGetFunctions(
    SQLHDBC        ConnectionHandle,
    SQLUSMALLINT   FunctionId,
    SQLUSMALLINT * SupportedPtr)
{
    return OdbcApiGuard::GuardedCall<DBC>("SQLGetFunctions", static_cast<SQLHANDLE>(ConnectionHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLGetFunctions";
        DBC* dbc = static_cast<DBC*>(ConnectionHandle);
        SQLRETURN ret = SQL_ERROR;

        if (dbc == nullptr) {
            return SQL_INVALID_HANDLE;
        }

        const std::lock_guard<std::recursive_mutex> lock_guard(dbc->lock);
        ClearError(dbc);

        // Query underlying driver if connection is established
        if (dbc->wrapped_dbc) {
            const ENV* env = dbc->env;
            const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLGetFunctions>(env->driver_lib_loader, RdsFuncNames::GetFunctions,
                dbc->wrapped_dbc, FunctionId, SupportedPtr
            );
            ret = RDS_ProcessLibRes(SQL_HANDLE_DBC, dbc, res);
        } else {
            // TODO - THIS IS HARDCODED
            // Will need to keep track of a map of the current implemented functions
            // as ODBC adds/removes functions in the future
            *SupportedPtr = SQL_TRUE;
            ret = SQL_SUCCESS;
        }

        return ret;
    });
}

SQLRETURN SQL_API SQLGetStmtOption(
    SQLHSTMT       StatementHandle,
    SQLUSMALLINT   Attribute,
    SQLPOINTER     ValuePtr)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLGetStmtOption", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLGetStmtOption";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLGetStmtOption>(env->driver_lib_loader, RdsFuncNames::GetStmtOption,
            stmt->wrapped_stmt, Attribute, ValuePtr
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLMoreResults(
    SQLHSTMT       StatementHandle)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLMoreResults", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLMoreResults";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLMoreResults>(env->driver_lib_loader, RdsFuncNames::MoreResults,
            stmt->wrapped_stmt
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLNumParams(
    SQLHSTMT       StatementHandle,
    SQLSMALLINT *  ParameterCountPtr)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLNumParams", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLNumParams";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLNumParams>(env->driver_lib_loader, RdsFuncNames::NumParams,
            stmt->wrapped_stmt, ParameterCountPtr
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLNumResultCols(
    SQLHSTMT       StatementHandle,
    SQLSMALLINT *  ColumnCountPtr)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLNumResultCols", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLNumResultCols";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLNumResultCols>(env->driver_lib_loader, RdsFuncNames::NumResultCols,
            stmt->wrapped_stmt, ColumnCountPtr
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLParamData(
    SQLHSTMT       StatementHandle,
    SQLPOINTER *   ValuePtrPtr)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLParamData", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLParamData";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);
        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }

        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLParamData>(env->driver_lib_loader, RdsFuncNames::ParamData,
            stmt->wrapped_stmt, ValuePtrPtr
        );

    #if UNICODE && !defined(_WIN32)
        stmt->put_data_char_conversion = false;
        if (res.fn_result == SQL_NEED_DATA && ValuePtrPtr && *ValuePtrPtr) {
            const bool use_4_base = dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesBaseDriver();
            const bool use_4_app = dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesUserApp();

            if (use_4_base || use_4_app) {
                // Check if this parameter was bound as SQL_C_TCHAR
                for (const auto& p : stmt->bound_param_buffers) {
                    if (p.app_ptr == *ValuePtrPtr && p.value_type == SQL_C_TCHAR) {
                        stmt->put_data_char_conversion = true;
                        break;
                    }
                }
            }
        }
    #endif

        const SQLRETURN ret = RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
        // Without the connection's lock, which SQLExecute takes before the statement's: only a call racing another
        // thread's change of this connection's autocommit or transaction can note a failure it needn't.
        NoteStatementResult(stmt->dbc, ret);
        return ret;
    });
}

SQLRETURN SQL_API SQLParamOptions(
    SQLHSTMT       StatementHandle,
    SQLULEN        Crow,
    SQLULEN *      FetchOffsetPtr)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLParamOptions", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLParamOptions";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLParamOptions>(env->driver_lib_loader, RdsFuncNames::ParamOptions,
            stmt->wrapped_stmt, Crow, FetchOffsetPtr
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLPutData(
    SQLHSTMT       StatementHandle,
    SQLPOINTER     DataPtr,
    SQLLEN         StrLen_or_Ind)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLPutData", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLPutData";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);
        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }

    #if UNICODE && !defined(_WIN32)
        // Only a positive byte length or SQL_NTS carries text; SQL_NULL_DATA, SQL_DEFAULT_PARAM etc. pass through.
        if (stmt->put_data_char_conversion && DataPtr != nullptr && (StrLen_or_Ind > 0 || StrLen_or_Ind == SQL_NTS)) {
            const bool use_4_base = dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesBaseDriver();
            const bool use_4_app = dbc->service_container->GetPluginService()->GetOdbcHelper()->GetUse4BytesUserApp();

            const SQLTCHAR* app_data = static_cast<const SQLTCHAR*>(DataPtr);

            // StrLen_or_Ind is a byte count, GetLenOfSqltcharArray expects characters.
            const SQLLEN char_len = StrLen_or_Ind > 0
                ? StrLen_or_Ind / static_cast<SQLLEN>(use_4_app ? sizeof(SQLTCHAR) * 2 : sizeof(SQLTCHAR))
                : StrLen_or_Ind;
            // GetLenOfSqltcharArray returns a buffer size (UTF-16 units + 1 for the NUL), not a unit count.
            const size_t buf_len = GetLenOfSqltcharArray(const_cast<SQLTCHAR*>(app_data), char_len, use_4_app);
            const size_t src_len = buf_len > 0 ? buf_len - 1 : 0;
            const size_t local_buf_size = use_4_base ? (src_len + 1) * 2 : src_len + 1;
            std::vector<SQLTCHAR> local_buf(local_buf_size, 0);

            if (use_4_app) {
                // Read exactly the characters supplied; a chunk is not NUL-terminated.
                std::u32string utf32;
                for (size_t i = 0; char_len == SQL_NTS || i < static_cast<size_t>(char_len); i++) {
                    const char32_t cp = ReadUtf32Char(app_data, i);
                    if (cp == 0) {
                        break;
                    }
                    utf32.push_back(cp);
                }
                const std::u16string utf16 = Utf::Utf32ToUtf16(utf32.data(), utf32.size());
                const size_t n = std::min(utf16.size(), src_len);
                std::copy_n(utf16.begin(), n, local_buf.begin());
                local_buf[n] = 0;
            } else {
                std::memcpy(local_buf.data(), app_data, src_len * sizeof(SQLTCHAR));
                local_buf[src_len] = 0;
            }

            if (use_4_base) {
                const size_t utf16_len = UShortStrlen(reinterpret_cast<const uint16_t*>(local_buf.data()));
                ExpandUTF16ToUTF32InPlace(local_buf.data(), utf16_len, local_buf.size());
            }

            const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLPutData>(
                env->driver_lib_loader, RdsFuncNames::PutData, stmt->wrapped_stmt, local_buf.data(), SQL_NTS);
            return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
        }
    #endif

        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLPutData>(env->driver_lib_loader, RdsFuncNames::PutData,
            stmt->wrapped_stmt, DataPtr, StrLen_or_Ind
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLRowCount(
    SQLHSTMT       StatementHandle,
    SQLLEN *       RowCountPtr)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLRowCount", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLRowCount";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLRowCount>(env->driver_lib_loader, RdsFuncNames::RowCount,
            stmt->wrapped_stmt, RowCountPtr
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLSetDescRec(
    SQLHDESC      DescriptorHandle,
    SQLSMALLINT   RecNumber,
    SQLSMALLINT   Type,
    SQLSMALLINT   SubType,
    SQLLEN        Length,
    SQLSMALLINT   Precision,
    SQLSMALLINT   Scale,
    SQLPOINTER    DataPtr,
    SQLLEN *      StringLengthPtr,
    SQLLEN *      IndicatorPtr)
{
    return OdbcApiGuard::GuardedCall<DESC>("SQLSetDescRec", static_cast<SQLHANDLE>(DescriptorHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLSetDescRec";
        if (!HasEnvAccess<DESC>(DescriptorHandle)) {
            return SQL_INVALID_HANDLE;
        }
        DESC* desc = static_cast<DESC*>(DescriptorHandle);
        const DBC* dbc = desc->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(desc->lock);

        if (!HasWrappedHandle(desc)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLSetDescRec>(env->driver_lib_loader, RdsFuncNames::SetDescRec,
            desc->wrapped_desc, RecNumber, Type, SubType, Length, Precision, Scale, DataPtr, StringLengthPtr, IndicatorPtr
        );
        return RDS_ProcessLibRes(SQL_HANDLE_DESC, desc, res);
    });
}

SQLRETURN SQL_API SQLSetEnvAttr(
    SQLHENV        EnvironmentHandle,
    SQLINTEGER     Attribute,
    SQLPOINTER     ValuePtr,
    SQLINTEGER     StringLength)
{
    return OdbcApiGuard::GuardedCall<ENV>("SQLSetEnvAttr", static_cast<SQLHANDLE>(EnvironmentHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLSetEnvAttr";
        return RDS_SQLSetEnvAttr(EnvironmentHandle, Attribute, ValuePtr, StringLength);
    });
}

SQLRETURN SQL_API SQLSetParam(
    SQLHSTMT       StatementHandle,
    SQLUSMALLINT   ParameterNumber,
    SQLSMALLINT    ValueType,
    SQLSMALLINT    ParameterType,
    SQLULEN        ColumnSize,
    SQLSMALLINT    DecimalDigits,
    SQLPOINTER     ParameterValuePtr,
    SQLLEN *       StrLen_or_IndPtr)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLSetParam", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLSetParam";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLSetParam>(env->driver_lib_loader, RdsFuncNames::SetParam,
            stmt->wrapped_stmt, ParameterNumber, ValueType, ParameterType, ColumnSize, DecimalDigits, ParameterValuePtr, StrLen_or_IndPtr
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLSetPos(
    SQLHSTMT       StatementHandle,
    SQLSETPOSIROW  RowNumber,
    SQLUSMALLINT   Operation,
    SQLUSMALLINT   LockType)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLSetPos", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLSetPos";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        ClearError(stmt);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLSetPos>(env->driver_lib_loader, RdsFuncNames::SetPos,
            stmt->wrapped_stmt, RowNumber, Operation, LockType
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLSetScrollOptions(
    SQLHSTMT       StatementHandle,
    SQLUSMALLINT   Concurrency,
    SQLLEN         KeysetSize,
    SQLUSMALLINT   RowsetSize)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLSetScrollOptions", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLSetScrollOptions";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLSetScrollOptions>(env->driver_lib_loader, RdsFuncNames::SetScrollOptions,
            stmt->wrapped_stmt, Concurrency, KeysetSize, RowsetSize
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLSetStmtOption(
    SQLHSTMT       StatementHandle,
    SQLUSMALLINT   Option,
    SQLULEN        Param)
{
    return OdbcApiGuard::GuardedCall<STMT>("SQLSetStmtOption", static_cast<SQLHANDLE>(StatementHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLSetStmtOption";
        if (!HasEnvAccess<STMT>(StatementHandle)) {
            return SQL_INVALID_HANDLE;
        }
        STMT* stmt = static_cast<STMT*>(StatementHandle);
        const DBC* dbc = stmt->dbc;
        const ENV* env = dbc->env;

        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);

        if (!HasWrappedHandle(stmt)) {
            return SQL_INVALID_HANDLE;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLSetStmtOption>(env->driver_lib_loader, RdsFuncNames::SetStmtOption,
            stmt->wrapped_stmt, Option, Param
        );
        return RDS_ProcessLibRes(SQL_HANDLE_STMT, stmt, res);
    });
}

SQLRETURN SQL_API SQLTransact(
    SQLHENV        EnvironmentHandle,
    SQLHDBC        ConnectionHandle,
    SQLUSMALLINT   CompletionType)
{
    return OdbcApiGuard::GuardedCall<ENV>("SQLTransact", static_cast<SQLHANDLE>(EnvironmentHandle), [&]() -> SQLRETURN {
        LOG(INFO) << "Entering SQLTransact";
        if (nullptr == EnvironmentHandle && nullptr == ConnectionHandle) {
            return SQL_INVALID_HANDLE;
        }

        return RDS_SQLEndTran(
            ConnectionHandle ? SQL_HANDLE_DBC : SQL_HANDLE_ENV,
            ConnectionHandle ? ConnectionHandle : EnvironmentHandle,
            static_cast<SQLSMALLINT>(CompletionType)
        );
    });
}
