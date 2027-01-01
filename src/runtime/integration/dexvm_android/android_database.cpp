#include "catalog.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "ogplay/hal/host_environment.h"
#include "ogplay/runtime/database/database_runtime.h"
#include "ogplay/runtime/dexvm/platform_tables.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "sqlite3.h"

namespace ogplay::runtime::android_intrinsics {
namespace {

using DbValue = DexVmAndroidContext::DatabaseValue;

[[noreturn]] void DbThrow(const std::string& message) {
    throw dx::VmJavaThrow{"Landroid/database/sqlite/SQLiteException;", message};
}

[[noreturn]] void DbThrow(const database::Error& error) {
    const char* descriptor;
    switch (error.Code() & 0xff) {
    case SQLITE_IOERR: descriptor = "Landroid/database/sqlite/SQLiteDiskIOException;"; break;
    case SQLITE_CORRUPT:
    case SQLITE_NOTADB: descriptor = "Landroid/database/sqlite/SQLiteDatabaseCorruptException;"; break;
    case SQLITE_CONSTRAINT: descriptor = "Landroid/database/sqlite/SQLiteConstraintException;"; break;
    case SQLITE_ABORT: descriptor = "Landroid/database/sqlite/SQLiteAbortException;"; break;
    case SQLITE_DONE: descriptor = "Landroid/database/sqlite/SQLiteDoneException;"; break;
    case SQLITE_FULL: descriptor = "Landroid/database/sqlite/SQLiteFullException;"; break;
    case SQLITE_MISUSE: descriptor = "Landroid/database/sqlite/SQLiteMisuseException;"; break;
    case SQLITE_PERM: descriptor = "Landroid/database/sqlite/SQLiteAccessPermException;"; break;
    case SQLITE_BUSY: descriptor = "Landroid/database/sqlite/SQLiteDatabaseLockedException;"; break;
    case SQLITE_LOCKED: descriptor = "Landroid/database/sqlite/SQLiteTableLockedException;"; break;
    case SQLITE_READONLY: descriptor = "Landroid/database/sqlite/SQLiteReadOnlyDatabaseException;"; break;
    case SQLITE_CANTOPEN: descriptor = "Landroid/database/sqlite/SQLiteCantOpenDatabaseException;"; break;
    case SQLITE_TOOBIG: descriptor = "Landroid/database/sqlite/SQLiteBlobTooBigException;"; break;
    case SQLITE_RANGE: descriptor = "Landroid/database/sqlite/SQLiteBindOrColumnIndexOutOfRangeException;"; break;
    case SQLITE_NOMEM: descriptor = "Landroid/database/sqlite/SQLiteOutOfMemoryException;"; break;
    case SQLITE_MISMATCH: descriptor = "Landroid/database/sqlite/SQLiteDatatypeMismatchException;"; break;
    case SQLITE_INTERRUPT: descriptor = "Landroid/os/OperationCanceledException;"; break;
    default: descriptor = "Landroid/database/sqlite/SQLiteException;"; break;
    }
    throw dx::VmJavaThrow{descriptor, error.what()};
}

template <typename Fn>
auto DbNative(Fn fn) {
    return [fn = std::move(fn)](dx::IntrinsicContext& call) -> dx::VmValue {
        try {
            return fn(call);
        } catch (const dx::VmJavaThrow&) {
            throw;
        } catch (const database::Error& error) {
            DbThrow(error);
        } catch (const std::exception& error) {
            DbThrow(error.what());
        }
    };
}

std::string DbString(dx::IntrinsicContext& call, const dx::VmObjectRef ref) {
    if (!ref.IsValid()) throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "null string"};
    return call.vm.StringUtf8(ref);
}

std::string ValueString(const DbValue& value) {
    if (std::holds_alternative<std::monostate>(value)) return {};
    if (const auto* text = std::get_if<std::string>(&value)) return *text;
    if (const auto* integer = std::get_if<std::int64_t>(&value)) return std::to_string(*integer);
    if (const auto* real = std::get_if<double>(&value)) return std::to_string(*real);
    return {};
}

}  // namespace

Decl Declare_android_database_CursorWindow_Natives(const Context& context) {
    const auto require = [context](const std::int32_t token) -> DexVmAndroidContext::CursorWindowState& {
        const auto found = context->cursor_windows.find(static_cast<std::uint32_t>(token));
        if (found == context->cursor_windows.end()) DbThrow("CursorWindow token is stale");
        return found->second;
    };
    const auto cell = [require](const std::int32_t token, const std::int32_t row,
                                const std::int32_t column) -> DbValue& {
        auto& window = require(token);
        if (row < 0 || column < 0 || static_cast<std::size_t>(row) >= window.rows.size() || column >= window.columns)
            DbThrow("CursorWindow index is invalid");
        return window.rows[static_cast<std::size_t>(row)][static_cast<std::size_t>(column)];
    };
    const auto value_cost = [](const DbValue& value) -> std::size_t {
        if (const auto* text = std::get_if<std::string>(&value)) return text->size() + 1U;
        if (const auto* blob = std::get_if<std::vector<std::byte>>(&value)) return blob->size();
        return 0U;
    };
    auto builder = dx::IntrinsicClassBuilder::Class(
        "Landroid/database/CursorWindow;", "Landroid/database/sqlite/SQLiteClosable;", {"Landroid/os/Parcelable;"});
    builder.MergesBootClass();
    builder.StaticMethod("nativeCreate", "(Ljava/lang/String;I)I", [context](dx::IntrinsicContext& call) {
        const auto size = call.arguments[1].AsInt();
        if (size <= 0) DbThrow("CursorWindow capacity is invalid");
        const auto token = context->next_cursor_window_token++;
        context->cursor_windows.emplace(
            token, DexVmAndroidContext::CursorWindowState{
                       call.arguments[0].ref.IsValid() ? call.vm.StringUtf8(call.arguments[0].ref) : "<unnamed>",
                       static_cast<std::size_t>(size)});
        return dx::VmValue::Int(static_cast<std::int32_t>(token));
    });
    builder.StaticMethod("nativeDispose", "(I)V", [context](dx::IntrinsicContext& call) {
        if (context->cursor_windows.erase(static_cast<std::uint32_t>(call.arguments[0].AsInt())) == 0)
            DbThrow("CursorWindow token is stale");
        return dx::VmValue::Void();
    });
    builder.StaticMethod("nativeClear", "(I)V", [require](dx::IntrinsicContext& call) {
        auto& window = require(call.arguments[0].AsInt());
        window.rows.clear();
        window.used = 0;
        return dx::VmValue::Void();
    });
    builder.StaticMethod("nativeGetNumRows", "(I)I", [require](dx::IntrinsicContext& call) {
        return dx::VmValue::Int(static_cast<std::int32_t>(require(call.arguments[0].AsInt()).rows.size()));
    });
    builder.StaticMethod("nativeSetNumColumns", "(II)Z", [require](dx::IntrinsicContext& call) {
        auto& window = require(call.arguments[0].AsInt());
        const auto columns = call.arguments[1].AsInt();
        if (columns < 0 || !window.rows.empty()) return dx::VmValue::Int(0);
        window.columns = columns;
        return dx::VmValue::Int(1);
    });
    builder.StaticMethod("nativeAllocRow", "(I)Z", [require](dx::IntrinsicContext& call) {
        auto& window = require(call.arguments[0].AsInt());
        const auto cost = static_cast<std::size_t>(window.columns) * 16U;
        if (window.used + cost > window.capacity) return dx::VmValue::Int(0);
        window.rows.emplace_back(static_cast<std::size_t>(window.columns));
        window.used += cost;
        return dx::VmValue::Int(1);
    });
    builder.StaticMethod("nativeFreeLastRow", "(I)V", [require, value_cost](dx::IntrinsicContext& call) {
        auto& window = require(call.arguments[0].AsInt());
        if (!window.rows.empty()) {
            std::size_t cost = static_cast<std::size_t>(window.columns) * 16U;
            for (const auto& value : window.rows.back())
                cost += value_cost(value);
            window.used -= std::min(window.used, cost);
            window.rows.pop_back();
        }
        return dx::VmValue::Void();
    });
    builder.StaticMethod("nativeGetType", "(III)I", [cell](dx::IntrinsicContext& call) {
        const auto& value = cell(call.arguments[0].AsInt(), call.arguments[1].AsInt(), call.arguments[2].AsInt());
        return dx::VmValue::Int(std::holds_alternative<std::monostate>(value) ? 0
                                : std::holds_alternative<std::int64_t>(value) ? 1
                                : std::holds_alternative<double>(value)       ? 2
                                : std::holds_alternative<std::string>(value)  ? 3
                                                                              : 4);
    });
    builder.StaticMethod("nativeGetLong", "(III)J", [cell](dx::IntrinsicContext& call) {
        const auto& v = cell(call.arguments[0].AsInt(), call.arguments[1].AsInt(), call.arguments[2].AsInt());
        if (const auto* integer = std::get_if<std::int64_t>(&v)) return dx::VmValue::Long(*integer);
        if (const auto* text = std::get_if<std::string>(&v))
            return dx::VmValue::Long(std::strtoll(text->c_str(), nullptr, 0));
        if (const auto* real = std::get_if<double>(&v)) return dx::VmValue::Long(static_cast<std::int64_t>(*real));
        if (std::holds_alternative<std::monostate>(v)) return dx::VmValue::Long(0);
        DbThrow("Unable to convert BLOB to long");
    });
    builder.StaticMethod("nativeGetDouble", "(III)D", [cell](dx::IntrinsicContext& call) {
        const auto& v = cell(call.arguments[0].AsInt(), call.arguments[1].AsInt(), call.arguments[2].AsInt());
        if (const auto* real = std::get_if<double>(&v)) return dx::VmValue::Double(*real);
        if (const auto* text = std::get_if<std::string>(&v))
            return dx::VmValue::Double(std::strtod(text->c_str(), nullptr));
        if (const auto* integer = std::get_if<std::int64_t>(&v))
            return dx::VmValue::Double(static_cast<double>(*integer));
        if (std::holds_alternative<std::monostate>(v)) return dx::VmValue::Double(0.0);
        DbThrow("Unable to convert BLOB to double");
    });
    builder.StaticMethod("nativeGetString", "(III)Ljava/lang/String;", [cell](dx::IntrinsicContext& call) {
        const auto& v = cell(call.arguments[0].AsInt(), call.arguments[1].AsInt(), call.arguments[2].AsInt());
        return dx::VmValue::Ref(std::holds_alternative<std::monostate>(v) ? dx::VmObjectRef{}
                                                                          : call.vm.NewStringUtf8(ValueString(v)));
    });
    builder.StaticMethod("nativeGetBlob", "(III)[B", [cell](dx::IntrinsicContext& call) {
        const auto& v = cell(call.arguments[0].AsInt(), call.arguments[1].AsInt(), call.arguments[2].AsInt());
        if (!std::holds_alternative<std::vector<std::byte>>(v)) return dx::VmValue::Ref(dx::VmObjectRef{});
        const auto& bytes = std::get<std::vector<std::byte>>(v);
        auto out = call.vm.Model().NewPrimitiveArray(call.vm.Linker().ResolveDescriptor("[B"), JniPrimitiveKind::byte,
                                                     static_cast<JniSize>(bytes.size()));
        call.vm.Model().WriteByteRegion(out, 0, bytes);
        return dx::VmValue::Ref(out);
    });
    const auto put = [require, value_cost](auto convert) {
        return [require, value_cost, convert](dx::IntrinsicContext& call) {
            auto& window = require(call.arguments[0].AsInt());
            const auto row = call.arguments[2].AsInt();
            const auto column = call.arguments[3].AsInt();
            if (row < 0 || column < 0 || static_cast<std::size_t>(row) >= window.rows.size() ||
                column >= window.columns)
                DbThrow("CursorWindow index is invalid");
            auto& target = window.rows[static_cast<std::size_t>(row)][static_cast<std::size_t>(column)];
            auto replacement = convert(call);
            const auto old_cost = value_cost(target);
            const auto new_cost = value_cost(replacement);
            if (new_cost > old_cost && window.used + (new_cost - old_cost) > window.capacity)
                return dx::VmValue::Int(0);
            window.used = window.used - old_cost + new_cost;
            target = std::move(replacement);
            return dx::VmValue::Int(1);
        };
    };
    builder.StaticMethod("nativePutLong", "(IJII)Z",
                         put([](dx::IntrinsicContext& c) -> DbValue { return c.arguments[1].AsLong(); }));
    builder.StaticMethod("nativePutDouble", "(IDII)Z",
                         put([](dx::IntrinsicContext& c) -> DbValue { return c.arguments[1].AsDouble(); }));
    builder.StaticMethod("nativePutString", "(ILjava/lang/String;II)Z", put([](dx::IntrinsicContext& c) -> DbValue {
                             return c.arguments[1].ref.IsValid() ? DbValue(c.vm.StringUtf8(c.arguments[1].ref))
                                                                 : DbValue(std::monostate{});
                         }));
    builder.StaticMethod("nativePutBlob", "(I[BII)Z", put([](dx::IntrinsicContext& c) -> DbValue {
                             return c.arguments[1].ref.IsValid()
                                        ? DbValue(c.vm.Model().ReadByteRegion(
                                              c.arguments[1].ref, 0, c.vm.Model().ArrayLength(c.arguments[1].ref)))
                                        : DbValue(std::monostate{});
                         }));
    builder.StaticMethod("nativePutNull", "(III)Z", [cell](dx::IntrinsicContext& c) {
        cell(c.arguments[0].AsInt(), c.arguments[1].AsInt(), c.arguments[2].AsInt()) = std::monostate{};
        return dx::VmValue::Int(1);
    });
    builder.StaticMethod("nativeGetName", "(I)Ljava/lang/String;", [require](dx::IntrinsicContext& c) {
        return dx::VmValue::Ref(c.vm.NewStringUtf8(require(c.arguments[0].AsInt()).name));
    });
    builder.StaticMethod("nativeCreateFromParcel", "(Landroid/os/Parcel;)I", [](dx::IntrinsicContext&) -> dx::VmValue {
        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                              "CursorWindow Parcel transport is outside the process boundary"};
    });
    builder.StaticMethod("nativeWriteToParcel", "(ILandroid/os/Parcel;)V", [](dx::IntrinsicContext&) -> dx::VmValue {
        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                              "CursorWindow Parcel transport is outside the process boundary"};
    });
    builder.StaticMethod(
        "nativeCopyStringToBuffer", "(IIILandroid/database/CharArrayBuffer;)V",
        [cell](dx::IntrinsicContext& call) -> dx::VmValue {
            const auto buffer = call.arguments[3].ref;
            if (!buffer.IsValid()) throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "buffer == null"};
            const auto& value = cell(call.arguments[0].AsInt(), call.arguments[1].AsInt(), call.arguments[2].AsInt());
            if (std::holds_alternative<std::vector<std::byte>>(value)) DbThrow("Unable to convert BLOB to string");
            const auto text = std::holds_alternative<std::monostate>(value)
                                  ? std::u16string{}
                                  : call.vm.Model().StringValue(call.vm.NewStringUtf8(ValueString(value)));
            const auto find_field = [&](const char* name, const char* descriptor) {
                const auto field =
                    call.vm.Linker().FindFieldRecursive(call.vm.Model().ObjectClass(buffer), name, descriptor);
                if (!field.has_value())
                    throw dx::DexVmError(dx::DexVmErrorReason::internal_invariant,
                                         "CharArrayBuffer field is unavailable");
                return call.vm.Linker().Field(*field).slot;
            };
            const auto data_slot = find_field("data", "[C");
            const auto size_slot = find_field("sizeCopied", "I");
            auto slots = call.vm.Model().InstanceSlots(buffer);
            auto data = dx::VmObjectRef(slots[data_slot].bits);
            if (!data.IsValid() || call.vm.Model().ArrayLength(data) < static_cast<JniSize>(text.size())) {
                data =
                    call.vm.Model().NewPrimitiveArray(call.vm.Linker().ResolveDescriptor("[C"),
                                                      JniPrimitiveKind::character, static_cast<JniSize>(text.size()));
                slots[data_slot] = {data.Value(), dx::SlotTag::ref};
            }
            for (std::size_t index = 0; index < text.size(); ++index)
                call.vm.Model().SetPrimitiveElement(data, static_cast<JniSize>(index), text[index]);
            slots[size_slot] = {static_cast<std::uint32_t>(text.size()), dx::SlotTag::cat1};
            return dx::VmValue::Void();
        });
    return std::move(builder).Build();
}

Decl Declare_android_database_sqlite_SQLiteConnection_Natives(const Context& context) {
    const auto connection = [context](std::int32_t token) {
        const auto found = context->sqlite_connections.find(static_cast<std::uint32_t>(token));
        if (found == context->sqlite_connections.end() || !found->second->IsOpen())
            DbThrow("SQLite connection token is stale");
        return found->second;
    };
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/database/sqlite/SQLiteConnection;", "Ljava/lang/Object;");
    builder.MergesBootClass();
    builder.StaticMethod(
        "nativeOpen", "(Ljava/lang/String;ILjava/lang/String;ZZ)I", DbNative([context](dx::IntrinsicContext& call) {
            if (context->vfs == nullptr) DbThrow("SQLite VFS is unavailable");
            const auto path = DbString(call, call.arguments[0].ref);
            const auto flags = call.arguments[1].AsInt();
            const auto token = context->next_sqlite_connection_token++;
            context->sqlite_connections.emplace(
                token,
                database::Connection::Open(
                    *context->vfs, path, {}, [context] { return context->WallTimeMillis(); }, hal::FillSecureRandom,
                    {.read_only = (flags & 0x00000001) != 0, .create = (flags & 0x10000000) != 0}));
            return dx::VmValue::Int(static_cast<std::int32_t>(token));
        }));
    builder.StaticMethod("nativeClose", "(I)V", DbNative([context, connection](dx::IntrinsicContext& call) {
                             const auto token = call.arguments[0].AsInt();
                             connection(token)->Close();
                             context->sqlite_connections.erase(static_cast<std::uint32_t>(token));
                             return dx::VmValue::Void();
                         }));
    builder.StaticMethod(
        "nativePrepareStatement", "(ILjava/lang/String;)I", DbNative([connection](dx::IntrinsicContext& call) {
            return dx::VmValue::Int(static_cast<std::int32_t>(
                connection(call.arguments[0].AsInt())->Prepare(DbString(call, call.arguments[1].ref))));
        }));
    builder.StaticMethod(
        "nativeFinalizeStatement", "(II)V", DbNative([connection](dx::IntrinsicContext& call) {
            connection(call.arguments[0].AsInt())->Finalize(static_cast<std::uint32_t>(call.arguments[1].AsInt()));
            return dx::VmValue::Void();
        }));
    builder.StaticMethod("nativeGetParameterCount", "(II)I", DbNative([connection](dx::IntrinsicContext& call) {
                             return dx::VmValue::Int(
                                 connection(call.arguments[0].AsInt())
                                     ->ParameterCount(static_cast<std::uint32_t>(call.arguments[1].AsInt())));
                         }));
    builder.StaticMethod(
        "nativeIsReadOnly", "(II)Z", DbNative([connection](dx::IntrinsicContext& call) {
            return dx::VmValue::Int(
                connection(call.arguments[0].AsInt())->IsReadOnly(static_cast<std::uint32_t>(call.arguments[1].AsInt()))
                    ? 1
                    : 0);
        }));
    builder.StaticMethod("nativeGetColumnCount", "(II)I", DbNative([connection](dx::IntrinsicContext& call) {
                             return dx::VmValue::Int(
                                 connection(call.arguments[0].AsInt())
                                     ->ColumnCount(static_cast<std::uint32_t>(call.arguments[1].AsInt())));
                         }));
    builder.StaticMethod(
        "nativeGetColumnName", "(III)Ljava/lang/String;", DbNative([connection](dx::IntrinsicContext& call) {
            return dx::VmValue::Ref(call.vm.NewStringUtf8(
                connection(call.arguments[0].AsInt())
                    ->ColumnName(static_cast<std::uint32_t>(call.arguments[1].AsInt()), call.arguments[2].AsInt())));
        }));
    const auto bind = [connection](auto value) {
        return DbNative([connection, value](dx::IntrinsicContext& call) {
            connection(call.arguments[0].AsInt())
                ->Bind(static_cast<std::uint32_t>(call.arguments[1].AsInt()), call.arguments[2].AsInt(), value(call));
            return dx::VmValue::Void();
        });
    };
    builder.StaticMethod("nativeBindNull", "(III)V",
                         bind([](dx::IntrinsicContext&) -> DbValue { return std::monostate{}; }));
    builder.StaticMethod("nativeBindLong", "(IIIJ)V",
                         bind([](dx::IntrinsicContext& call) -> DbValue { return call.arguments[3].AsLong(); }));
    builder.StaticMethod("nativeBindDouble", "(IIID)V",
                         bind([](dx::IntrinsicContext& call) -> DbValue { return call.arguments[3].AsDouble(); }));
    builder.StaticMethod(
        "nativeBindString", "(IIILjava/lang/String;)V",
        bind([](dx::IntrinsicContext& call) -> DbValue { return DbString(call, call.arguments[3].ref); }));
    builder.StaticMethod("nativeBindBlob", "(III[B)V", bind([](dx::IntrinsicContext& call) -> DbValue {
                             return call.vm.Model().ReadByteRegion(call.arguments[3].ref, 0,
                                                                   call.vm.Model().ArrayLength(call.arguments[3].ref));
                         }));
    builder.StaticMethod(
        "nativeResetStatementAndClearBindings", "(II)V", DbNative([connection](dx::IntrinsicContext& call) {
            connection(call.arguments[0].AsInt())->Reset(static_cast<std::uint32_t>(call.arguments[1].AsInt()));
            return dx::VmValue::Void();
        }));
    builder.StaticMethod(
        "nativeExecute", "(II)V", DbNative([connection](dx::IntrinsicContext& call) {
            connection(call.arguments[0].AsInt())->Execute(static_cast<std::uint32_t>(call.arguments[1].AsInt()));
            return dx::VmValue::Void();
        }));
    builder.StaticMethod("nativeExecuteForLong", "(II)J", DbNative([connection](dx::IntrinsicContext& call) {
                             const auto value =
                                 connection(call.arguments[0].AsInt())
                                     ->ExecuteScalar(static_cast<std::uint32_t>(call.arguments[1].AsInt()));
                             if (const auto* integer = std::get_if<std::int64_t>(&value))
                                 return dx::VmValue::Long(*integer);
                             return dx::VmValue::Long(std::stoll(ValueString(value)));
                         }));
    builder.StaticMethod(
        "nativeExecuteForString", "(II)Ljava/lang/String;", DbNative([connection](dx::IntrinsicContext& call) {
            const auto value = connection(call.arguments[0].AsInt())
                                   ->ExecuteScalar(static_cast<std::uint32_t>(call.arguments[1].AsInt()));
            return dx::VmValue::Ref(std::holds_alternative<std::monostate>(value)
                                        ? dx::VmObjectRef{}
                                        : call.vm.NewStringUtf8(ValueString(value)));
        }));
    builder.StaticMethod("nativeExecuteForChangedRowCount", "(II)I", DbNative([connection](dx::IntrinsicContext& call) {
                             auto db = connection(call.arguments[0].AsInt());
                             db->Execute(static_cast<std::uint32_t>(call.arguments[1].AsInt()));
                             return dx::VmValue::Int(db->ChangedRows());
                         }));
    builder.StaticMethod("nativeExecuteForLastInsertedRowId", "(II)J",
                         DbNative([connection](dx::IntrinsicContext& call) {
                             auto db = connection(call.arguments[0].AsInt());
                             db->Execute(static_cast<std::uint32_t>(call.arguments[1].AsInt()));
                             return dx::VmValue::Long(db->ChangedRows() > 0 ? db->LastInsertRowId() : -1);
                         }));
    builder.StaticMethod(
        "nativeExecuteForCursorWindow", "(IIIIIZ)J", DbNative([context, connection](dx::IntrinsicContext& call) {
            const auto found = context->cursor_windows.find(static_cast<std::uint32_t>(call.arguments[2].AsInt()));
            if (found == context->cursor_windows.end()) DbThrow("CursorWindow token is stale");
            auto& window = found->second;
            auto result =
                connection(call.arguments[0].AsInt())
                    ->QueryWindow(static_cast<std::uint32_t>(call.arguments[1].AsInt()), call.arguments[3].AsInt(),
                                  call.arguments[4].AsInt(), call.arguments[5].AsInt() != 0, window.capacity);
            window.rows = std::move(result.rows);
            window.used = result.used;
            window.columns = result.columns;
            return dx::VmValue::Long((static_cast<std::int64_t>(result.start_position) << 32) |
                                     static_cast<std::uint32_t>(result.total_rows));
        }));
    builder.StaticMethod("nativeGetDbLookaside", "(I)I", [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); });
    builder.StaticMethod("nativeCancel", "(I)V", DbNative([connection](dx::IntrinsicContext& call) {
                             connection(call.arguments[0].AsInt())->Cancel();
                             return dx::VmValue::Void();
                         }));
    builder.StaticMethod("nativeResetCancel", "(IZ)V", [](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
    builder.StaticMethod(
        "nativeRegisterLocalizedCollators", "(ILjava/lang/String;)V",
        DbNative([connection](dx::IntrinsicContext& call) -> dx::VmValue {
            connection(call.arguments[0].AsInt())->RegisterLocalizedCollators(DbString(call, call.arguments[1].ref));
            return dx::VmValue::Void();
        }));
    builder.StaticMethod("nativeRegisterCustomFunction", "(ILandroid/database/sqlite/SQLiteCustomFunction;)V",
                         [](dx::IntrinsicContext&) -> dx::VmValue {
                             throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                                                   "custom SQLite functions are unavailable"};
                         });
    builder.StaticMethod("nativeExecuteForBlobFileDescriptor", "(II)I",
                         [](dx::IntrinsicContext&) { return dx::VmValue::Int(-1); });
    return std::move(builder).Build();
}

Decl Declare_android_database_sqlite_SQLiteDebug_Natives(const Context&) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/database/sqlite/SQLiteDebug;", "Ljava/lang/Object;");
    builder.MergesBootClass();
    builder.StaticMethod("nativeGetPagerStats", "(Landroid/database/sqlite/SQLiteDebug$PagerStats;)V",
                         [](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
    return std::move(builder).Build();
}

Decl Declare_android_database_sqlite_SQLiteConnection_Operation_Overrides(const Context&) {
    auto builder =
        dx::IntrinsicClassBuilder::Class("Landroid/database/sqlite/SQLiteConnection$Operation;", "Ljava/lang/Object;");
    builder.MergesBootClass();
    // sDateFormat is used only by verbose operation diagnostics. Normal SQL
    // execution never reads it; keep it null until NativeDecimalFormat exists.
    builder.ClassInitializer([](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
    return std::move(builder).Build();
}

Decl Declare_android_database_sqlite_SQLiteGlobal_Natives(const Context&) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/database/sqlite/SQLiteGlobal;", "Ljava/lang/Object;");
    builder.MergesBootClass();
    builder.StaticMethod("nativeReleaseMemory", "()I", [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); });
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime {

void RegisterAndroidDatabaseStateTables(dexvm::Interpreter& vm, const std::shared_ptr<DexVmAndroidContext>& context) {
    if (context == nullptr) return;
    vm.RegisterIntrinsicStateTable(
        {"android.database",
         [context](const dexvm::VmObjectRef owner, const dexvm::VmRootVisitor& visit) {
             if (const auto found = context->sqlite_helpers.find(owner.Value());
                 found != context->sqlite_helpers.end() && found->second.database.IsValid()) {
                 visit(found->second.database);
             }
         },
         [context](const dexvm::VmObjectRef owner) { context->sqlite_helpers.erase(owner.Value()); },
         {},
         [context](const dexvm::VmRootVisitor& visit) {
             for (const auto& [owner, helper] : context->sqlite_helpers)
                 visit(dexvm::VmObjectRef(owner));
         }});
}

void ReleaseAndroidDatabaseResources(const std::shared_ptr<DexVmAndroidContext>& context) {
    if (context == nullptr) return;
    for (auto& [token, connection] : context->sqlite_connections) {
        static_cast<void>(token);
        if (connection && connection->IsOpen()) connection->Close();
    }
    context->sqlite_connections.clear();
    context->cursor_windows.clear();
}

}  // namespace ogplay::runtime
