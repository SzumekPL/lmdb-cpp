#pragma once
// C++17/C++23 RAII wrapper for LMDB 1.0.2: Env, ReadTxn, WriteTxn and Cursor. Errors carry the MDB_*
// code (lmdb::errc) or the system error as std::error_code. A missing key is not an error.

#include <lmdb.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _WIN32
// As in <windows.h>, which this header does not need otherwise.
union _LARGE_INTEGER;
extern "C" __declspec(dllimport) int __stdcall GetFileSizeEx(void* file, union _LARGE_INTEGER* size);
#endif

namespace lmdb {

// errc, category(), Error, Options, Dbi and shared:: are shared by the C++17 and C++23 variants below:
// one category object and one list of open environments in a program that mixes both standards.

// The MDB_* codes of lmdb.h, as std::error_code: e.code == lmdb::errc::map_full.
enum class errc {
    keyexist = MDB_KEYEXIST,
    notfound = MDB_NOTFOUND,
    page_notfound = MDB_PAGE_NOTFOUND,
    corrupted = MDB_CORRUPTED,
    panic = MDB_PANIC,
    version_mismatch = MDB_VERSION_MISMATCH,
    invalid = MDB_INVALID,
    map_full = MDB_MAP_FULL,
    dbs_full = MDB_DBS_FULL,
    readers_full = MDB_READERS_FULL,
    tls_full = MDB_TLS_FULL,
    txn_full = MDB_TXN_FULL,
    cursor_full = MDB_CURSOR_FULL,
    page_full = MDB_PAGE_FULL,
    map_resized = MDB_MAP_RESIZED,
    incompatible = MDB_INCOMPATIBLE,
    bad_rslot = MDB_BAD_RSLOT,
    bad_txn = MDB_BAD_TXN,
    bad_valsize = MDB_BAD_VALSIZE,
    bad_dbi = MDB_BAD_DBI,
    problem = MDB_PROBLEM,
    bad_checksum = MDB_BAD_CHECKSUM,
    crypto_fail = MDB_CRYPTO_FAIL,
    env_encryption = MDB_ENV_ENCRYPTION,
    txn_pending = MDB_TXN_PENDING,
    cant_rollback = MDB_CANT_ROLLBACK,
    dbis_busy = MDB_DBIS_BUSY,
    short_write = MDB_SHORT_WRITE,
    env_busy = MDB_ENV_BUSY,
    is_readonly = MDB_IS_READONLY,
    addr_busy = MDB_ADDR_BUSY,
};

} // namespace lmdb

template <>
struct std::is_error_code_enum<lmdb::errc> : std::true_type {};

namespace lmdb {

// name() "lmdb"; message() is mdb_strerror()'s text.
inline const std::error_category& category() noexcept
{
    struct Category : std::error_category {
        const char* name() const noexcept override { return "lmdb"; }
        std::string message(int c) const override
        {
            // Only for MDB_* codes: on Windows mdb_strerror returns a dangling pointer for other values.
            return c >= MDB_KEYEXIST && c <= MDB_LAST_ERRCODE ? mdb_strerror(c) : "unknown LMDB error";
        }
    };
    static const Category c;
    return c;
}

inline std::error_code make_error_code(errc e) noexcept { return {static_cast<int>(e), category()}; }

struct Error {
    std::error_code code; // compare: e.code == lmdb::errc::map_full, e.code == std::errc::no_such_file_or_directory
    std::string message;  // code.message(), or what exactly was misused when this wrapper refused the call
};

// What a system crash (not a crash of the program) can do to committed transactions.
enum class Sync {
    Full,   // nothing: commit() waits for the disk
    NoMeta, // MDB_NOMETASYNC: undo the last one, the database stays intact
    None,   // MDB_NOSYNC: undo the last ones or corrupt the database; call Env::sync() yourself
};

struct Options {
    std::size_t mapSize = 0;    // largest size of the database, in bytes; 0: what the file has, 1 MiB for a new one
    unsigned maxDbs = 0;        // how many named databases can be opened
    unsigned maxReaders = 126;  // read transactions at one time, in all processes together; the limit of the process
                                // that opened the database first counts, or a larger one left in the lock file
    bool readOnly = false;      // MDB_RDONLY: the database must exist
    bool noSubdir = false;      // MDB_NOSUBDIR: the path is the data file, not its folder; the lock file adds "-lock"
    Sync sync = Sync::Full;
    unsigned mode = 0644;       // permissions of new files; not used on Windows
};

// A database inside an Env, from Env::mainDb, openDb or createDb: a small value, valid as long as
// that Env, in transactions begun after it was opened. Anything else gives std::errc::invalid_argument.
struct Dbi {
    MDB_dbi handle = 0;
    std::uint64_t env = 0; // the number of its Env: C would take the handle as another database of any Env
};

// Can one key have many values (MDB_DUPSORT)?
enum class Keys { Unique, Duplicates };

namespace shared {

// mdb.c returns MDB_* codes (negative), errno values and, on Windows, GetLastError() values. There only
// ENOMEM and EINVAL are errno values; mdb_strerror tells them apart the same way.
inline std::error_code code(int rc) noexcept
{
    if (rc < 0)
        return {rc, category()};
#ifdef _WIN32
    if (rc != ENOMEM && rc != EINVAL)
        return {rc, std::system_category()};
#endif
    return {rc, std::generic_category()};
}

struct EnvState;

struct OpenEnvs {
    std::mutex mutex; // also guards mdb_env_open, which fills static variables on Windows
    std::vector<const EnvState*> list;
};

inline OpenEnvs& openEnvs()
{
    static OpenEnvs& o = *new OpenEnvs; // never destroyed: a static Env may close after any other static
    return o;
}

// Owned by the Env and by each of its live transactions, so the environment closes after the last of them.
struct EnvState {
    MDB_env* env = nullptr;           // nullptr: closed after a failed resize
    std::filesystem::path data;       // the data file
    std::atomic<int> txns{0};         // live transactions; -1 while the map is being resized
    std::atomic<std::thread::id> writer{}; // the thread with the write transaction
    std::mutex dbiMutex;              // only one transaction at a time may open databases
    bool fileMap = false;             // Windows, readOnly: C maps the file only as long as it is, not mapSize bytes
    long long mappedSize = 0;         // fileMap: so many bytes are surely in the map,
    mdb_size_t mappedTxn = 0;         // and so is every page of the transactions up to this one
    const std::uint64_t id = nextId();

    EnvState() = default;
    EnvState(const EnvState&) = delete;
    EnvState& operator=(const EnvState&) = delete;
    ~EnvState()
    {
        const std::lock_guard<std::mutex> lock(openEnvs().mutex);
        close();
    }

    MDB_envinfo info() const noexcept
    {
        MDB_envinfo i{};
        if (env)
            mdb_env_info(env, &i);
        return i;
    }

    long long fileSize() const noexcept // fileMap only
    {
        long long size = 0;
#ifdef _WIN32
        mdb_filehandle_t file = nullptr;
        mdb_env_get_fd(env, &file);
        GetFileSizeEx(file, reinterpret_cast<union _LARGE_INTEGER*>(&size));
#endif
        return size;
    }

    // Can a transaction that has just begun have pages outside of the map? C compares only the last page with
    // mapSize. The size alone does not tell: a writer makes the file longer long before it commits.
    bool outgrown() const noexcept
    {
        return fileMap && info().me_last_txnid != mappedTxn && fileSize() > mappedSize;
    }

    // With openEnvs().mutex locked: if it fails it closes the environment, because C has dropped the old map by
    // then, and on Windows closing unmaps the old address again, where another open() must not be yet.
    int resize(std::size_t mapSize)
    {
        if (fileMap) { // before the new map: whatever is written by now will be in it
            mappedTxn = info().me_last_txnid;
            mappedSize = fileSize();
        }
        const int rc = mdb_env_set_mapsize(env, mapSize);
        if (rc)
            close();
        return rc;
    }

    bool enter() noexcept
    {
        int n = txns.load();
        while (n >= 0)
            if (txns.compare_exchange_weak(n, n + 1))
                return true;
        return false;
    }

    static std::uint64_t nextId() noexcept
    {
        static std::atomic<std::uint64_t> last{0};
        return ++last;
    }

private:
    void close() // with openEnvs().mutex locked
    {
        std::vector<const EnvState*>& list = openEnvs().list;
        mdb_env_close(std::exchange(env, nullptr));
        list.erase(std::remove(list.begin(), list.end(), this), list.end());
    }
};

struct CursorState;

// Owned by the transaction and by its cursors, which find txn == nullptr after its end.
struct TxnState {
    std::shared_ptr<EnvState> env;
    MDB_txn* txn = nullptr;
    bool write = false;
    std::vector<CursorState*> cursors;

    TxnState() = default;
    TxnState(const TxnState&) = delete;
    TxnState& operator=(const TxnState&) = delete;

    // Commits or aborts; C frees the MDB_txn in both cases, also when the commit fails.
    int end(bool commit) noexcept
    {
        if (!txn)
            return 0;
        // Before the end: mdb_cursor_close reads its transaction, which C has freed by then (1.0.2,
        // MDB_CURSOR_UNREF), and in a write transaction C has freed the cursors too.
        closeCursors();
        if (write && env->writer == std::this_thread::get_id())
            env->writer = std::thread::id();
        MDB_txn* t = std::exchange(txn, nullptr);
        int rc = 0;
        if (commit)
            rc = mdb_txn_commit(t);
        else
            mdb_txn_abort(t);
        --env->txns;
        env.reset();
        return rc;
    }

    void closeCursors() noexcept;
    void closeCursors(MDB_dbi dbi) noexcept;
};

// A cursor of the wrapper. In a write transaction it remembers its last entry, and every write to its
// database closes the C cursor: 1.0.2 moves the open cursors along, but with Keys::Duplicates, or on the
// last entry, they may then repeat or skip entries or fail (sub-cursors with a wrong C_DEL or C_EOF).
struct CursorState {
    enum class Place { Start, Entry, End }; // before all entries, on the last one given, after all entries

    std::shared_ptr<TxnState> txn;
    MDB_dbi dbi = 0;
    bool duplicates = false;
    MDB_cursor* cursor = nullptr; // with Place::Entry it stands on that entry, or is nullptr
    Place place = Place::Start;
    std::string key, value; // of that entry, in a write transaction; the value only with Keys::Duplicates

    CursorState() = default;
    CursorState(const CursorState&) = delete;
    CursorState& operator=(const CursorState&) = delete;
    ~CursorState()
    {
        close();
        if (txn)
            txn->cursors.erase(std::remove(txn->cursors.begin(), txn->cursors.end(), this), txn->cursors.end());
    }

    void close() noexcept { mdb_cursor_close(std::exchange(cursor, nullptr)); }

    int get(MDB_cursor_op op, MDB_val& k, MDB_val& v) noexcept
    {
        int rc = cursor ? 0 : mdb_cursor_open(txn->txn, dbi, &cursor);
        if (!rc)
            rc = mdb_cursor_get(cursor, &k, &v, op);
        if (rc && txn->write) // it may stand anywhere now
            close();
        return rc;
    }
};

inline void TxnState::closeCursors() noexcept
{
    for (CursorState* c : cursors)
        c->close();
}
inline void TxnState::closeCursors(MDB_dbi dbi) noexcept
{
    for (CursorState* c : cursors)
        if (c->dbi == dbi)
            c->close();
}

} // namespace shared
} // namespace lmdb

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace lmdb { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace lmdb { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

// The bytes of a key or a value, not owned: a std::string_view that also takes spans, vectors and arrays
// of std::uint8_t, and literals with a NUL inside. A View returned by get() or a cursor points into the
// database: it dies with the transaction, and in a WriteTxn already at the next put, insert or del. Never
// pass it to put or insert of that WriteTxn: C may move the bytes first and store wrong ones, without an
// error. Make a std::string of it: txn.put(db, "b", std::string(*value)). del takes it: C reads it before
// it changes a page.
class View : public std::string_view {
public:
    View() = default;

    // Classes only. Not a char*: a key or value may have a NUL inside or none at its end. Say std::string_view(p, n).
    template <class T,
              std::enable_if_t<std::is_class_v<T> && std::is_convertible_v<const T&, std::string_view>, int> = 0>
    View(const T& text) : std::string_view(text)
    {
    }

    // A literal or a constant array: all of it, but for one NUL at its end. A NUL inside is data. So is what follows
    // the text in a buffer seen as const, like a char name[32] of a const struct: say std::string_view(name).
    template <std::size_t N>
    View(const char (&text)[N]) : std::string_view(text, text[N - 1] == '\0' ? N - 1 : N)
    {
    }

    // A buffer, not text: say how much of it is data, std::string_view(buf, n).
    template <std::size_t N>
    View(char (&)[N]) = delete;

    template <class T, std::enable_if_t<!std::is_convertible_v<const T&, std::string_view> &&
                                            std::is_convertible_v<const T&, span<const std::uint8_t>>, int> = 0>
    View(const T& data) : View(span<const std::uint8_t>(data), 0)
    {
    }

    span<const std::uint8_t> bytes() const noexcept
    {
        return {reinterpret_cast<const std::uint8_t*>(data()), size()};
    }

private:
    View(span<const std::uint8_t> s, int) : std::string_view(reinterpret_cast<const char*>(s.data()), s.size()) {}
};

// What a cursor points to.
struct Entry {
    View key;
    View value;
};

namespace detail {

inline unexpected<Error> fail(std::error_code e) { return unexpected<Error>(Error{e, e.message()}); }
inline unexpected<Error> fail(int rc) { return fail(shared::code(rc)); }
inline unexpected<Error> fail(std::errc e, const char* why)
{
    return unexpected<Error>(Error{std::make_error_code(e), why});
}

// Never a null pointer: C gives it to memcpy also when the size is 0.
inline MDB_val val(View v) noexcept { return {v.size(), const_cast<char*>(v.empty() ? "" : v.data())}; }
inline View view(const MDB_val& v) noexcept
{
    return std::string_view(static_cast<const char*>(v.mv_data), v.mv_size);
}

inline Result<std::shared_ptr<shared::TxnState>> begin(const std::shared_ptr<shared::EnvState>& env, bool write)
{
    if (!env) // moved-from Env
        return fail(EINVAL);
    // C deadlocks here on Linux; on Windows it lets both use, and corrupt, the same transaction.
    if (write && env->writer == std::this_thread::get_id())
        return fail(std::errc::resource_deadlock_would_occur, "this thread already has a write transaction");
    auto t = std::make_shared<shared::TxnState>();
    if (!env->enter())
        return fail(std::errc::device_or_resource_busy, "the environment is being resized");
    int rc = env->env ? mdb_txn_begin(env->env, nullptr, write ? 0 : MDB_RDONLY, &t->txn) : MDB_PANIC;
    if (!rc && env->outgrown()) {
        mdb_txn_abort(t->txn);
        rc = MDB_MAP_RESIZED;
    }
    if (rc) {
        --env->txns;
        t->txn = nullptr;
        return fail(rc);
    }
    t->env = env;
    t->write = write;
    if (write)
        env->writer = std::this_thread::get_id();
    return t;
}

} // namespace detail

// Walks a database in key order. Move-only. The end of its transaction closes it: later calls give bad_txn.
// Every function gives std::nullopt when there is no such entry. With Keys::Duplicates each value of
// a key is an entry of its own, in order.
//   for (auto e = orThrow(c.first()); e; e = orThrow(c.next())) use(e->key, e->value);
// Any put, insert or del on the way is fine: next() and prev() give the neighbours of the last entry given,
// as the database is now, also if that entry is gone.
class Cursor {
public:
    Result<std::optional<Entry>> first() { return get(MDB_FIRST); }
    Result<std::optional<Entry>> last() { return get(MDB_LAST); }
    Result<std::optional<Entry>> next() { return step(true); }  // on a new cursor: first()
    Result<std::optional<Entry>> prev() { return step(false); } // on a new cursor: last()

    // The first entry whose key is not less than `key`. If there is none, next() gives std::nullopt and
    // prev() the last entry. Errors: bad_valsize (empty key).
    Result<std::optional<Entry>> lowerBound(View key) { return get(MDB_SET_RANGE, key); }

private:
    friend class ReadTxn;
    using Place = shared::CursorState::Place;
    explicit Cursor(std::unique_ptr<shared::CursorState> s) noexcept : state_(std::move(s)) {}

    bool open() const noexcept { return state_ && state_->txn->txn; }

    Result<std::optional<Entry>> get(MDB_cursor_op op, View key = {})
    {
        if (!open())
            return detail::fail(MDB_BAD_TXN);
        shared::CursorState& s = *state_;
        MDB_val k = detail::val(key), v{};
        const int rc = s.get(op, k, v);
        if (rc == MDB_NOTFOUND) {
            if (op == MDB_SET_RANGE)
                s.place = Place::End;
            return std::optional<Entry>();
        }
        if (rc)
            return detail::fail(rc);
        s.place = Place::Entry;
        if (s.txn->write) {
            s.key = detail::view(k);
            if (s.duplicates)
                s.value = detail::view(v);
        }
        return Entry{detail::view(k), detail::view(v)};
    }

    Result<std::optional<Entry>> step(bool forward)
    {
        if (!open())
            return detail::fail(MDB_BAD_TXN);
        shared::CursorState& s = *state_;
        if (s.place == Place::Start)
            return get(forward ? MDB_FIRST : MDB_LAST);
        if (s.place == Place::End) // C would read past the last entry of the page here
            return forward ? Result<std::optional<Entry>>(std::optional<Entry>()) : get(MDB_LAST);
        const MDB_cursor_op move = forward ? MDB_NEXT : MDB_PREV;
        if (s.cursor)
            return get(move);

        // Closed by a write: search for the last entry, or for the first one after it if it is gone.
        MDB_val k = detail::val(s.key), v = detail::val(s.value);
        int rc = s.duplicates ? s.get(MDB_GET_BOTH_RANGE, k, v) : MDB_NOTFOUND;
        if (!rc)
            return get(forward && detail::view(v) != s.value ? MDB_GET_CURRENT : move);
        if (rc == MDB_NOTFOUND)
            rc = s.get(MDB_SET_RANGE, k = detail::val(s.key), v);
        if (rc == MDB_NOTFOUND)
            return forward ? Result<std::optional<Entry>>(std::optional<Entry>()) : get(MDB_LAST);
        if (rc)
            return detail::fail(rc);
        if (detail::view(k) != s.key)
            return get(forward ? MDB_GET_CURRENT : move);
        if (!s.duplicates)
            return get(move);
        // The key has only values before s.value.
        if (forward)
            return get(MDB_NEXT_NODUP);
        rc = s.get(MDB_LAST_DUP, k, v);
        return rc ? Result<std::optional<Entry>>(detail::fail(rc)) : get(MDB_GET_CURRENT);
    }

    std::unique_ptr<shared::CursorState> state_;
};

// A snapshot of the environment, from Env::beginRead. Move-only; the destructor ends it. One thread
// has it at a time; a thread can have many, also next to a WriteTxn. Keep it short: as long as it
// lives, the pages it can see are not reused and the file grows.
// After abort() or a move from it every call gives bad_txn.
class ReadTxn {
public:
    ReadTxn(ReadTxn&&) noexcept = default;
    ReadTxn& operator=(ReadTxn&& o) noexcept
    {
        if (this != &o) {
            abort();
            state_ = std::move(o.state_);
        }
        return *this;
    }
    ~ReadTxn() { abort(); }

    // The value of the key, std::nullopt if there is none; the first one with Keys::Duplicates.
    // Errors: bad_valsize (empty key).
    Result<std::optional<View>> get(Dbi db, View key) const
    {
        if (const auto e = check(db))
            return detail::fail(e);
        MDB_val k = detail::val(key), v{};
        const int rc = mdb_get(state_->txn, db.handle, &k, &v);
        if (rc == MDB_NOTFOUND)
            return std::optional<View>();
        if (rc)
            return detail::fail(rc);
        return detail::view(v);
    }

    Result<Cursor> cursor(Dbi db) const
    {
        if (const auto e = check(db))
            return detail::fail(e);
        auto c = std::make_unique<shared::CursorState>();
        c->dbi = db.handle;
        unsigned flags = 0;
        int rc = mdb_dbi_flags(state_->txn, db.handle, &flags);
        if (!rc)
            rc = mdb_cursor_open(state_->txn, db.handle, &c->cursor);
        if (rc)
            return detail::fail(rc);
        c->duplicates = (flags & MDB_DUPSORT) != 0;
        c->txn = state_;
        state_->cursors.push_back(c.get());
        return Cursor(std::move(c));
    }

    // Ends the transaction, without its changes if it is a WriteTxn.
    void abort() noexcept
    {
        if (state_)
            state_->end(false);
        state_.reset();
    }

protected:
    friend class Env;
    explicit ReadTxn(std::shared_ptr<shared::TxnState> s) noexcept : state_(std::move(s)) {}

    std::error_code check(Dbi db) const noexcept
    {
        if (!state_)
            return errc::bad_txn;
        return db.env == state_->env->id ? std::error_code() : shared::code(EINVAL);
    }

    std::shared_ptr<shared::TxnState> state_;
};

// The one write transaction of the environment, from Env::beginWrite; it reads too, also its own
// changes. The destructor aborts it. End it in the thread that began it: C ties the write lock to that thread.
// Errors of put, insert and del: bad_valsize (an empty key, a key over Env::maxKeySize(), a value of
// 4 GiB or more, on Windows of about 1 GiB; with Keys::Duplicates the key limits hold for the value
// too), map_full (Env::resize), txn_full. After most errors other than bad_valsize only abort() is left: bad_txn.
class WriteTxn : public ReadTxn {
public:
    // Stores the value, replacing the old one; with Keys::Duplicates adds it next to the others.
    Result<void> put(Dbi db, View key, View value)
    {
        auto stored = store(db, key, value, 0);
        return stored ? Result<void>() : unexpected<Error>(std::move(stored.error()));
    }

    // Stores the value only if the key is not there yet (MDB_NOOVERWRITE); false: it is, nothing changed.
    Result<bool> insert(Dbi db, View key, View value) { return store(db, key, value, MDB_NOOVERWRITE); }

    // Deletes the key with all its values; false: it was not there.
    Result<bool> del(Dbi db, View key) { return remove(db, key, nullptr); }

    // Deletes one value of the key; false: it was not there. Errors: incompatible (not Keys::Duplicates:
    // C would ignore the value and delete whatever the key has).
    Result<bool> del(Dbi db, View key, View value)
    {
        if (const auto e = check(db))
            return detail::fail(e);
        unsigned flags = 0;
        if (const int rc = mdb_dbi_flags(state_->txn, db.handle, &flags))
            return detail::fail(rc);
        if (!(flags & MDB_DUPSORT))
            return detail::fail(MDB_INCOMPATIBLE);
        MDB_val v = detail::val(value);
        return remove(db, key, &v);
    }

    // Makes the changes permanent and ends the transaction, also when it fails: then all of them are lost.
    // Errors: bad_txn (an earlier call failed), map_full, the system's write errors, and
    // operation_not_permitted in a thread that did not begin it (the only one that leaves it open).
    Result<void> commit()
    {
        if (!state_)
            return detail::fail(MDB_BAD_TXN);
        if (state_->env->writer != std::this_thread::get_id())
            return detail::fail(std::errc::operation_not_permitted, "commit in the thread that began the transaction");
        const int rc = state_->end(true);
        state_.reset();
        return rc ? Result<void>(detail::fail(rc)) : Result<void>();
    }

private:
    friend class Env;
    using ReadTxn::ReadTxn;

    Result<bool> store(Dbi db, View key, View value, unsigned flags)
    {
        if (const auto e = check(db))
            return detail::fail(e);
#ifdef _WIN32
        // C writes a value in pieces of 1 GiB (32-bit: 512 MiB), but counts it as one: past the end of an array.
        if (value.size() > (std::size_t{1} << (sizeof(std::size_t) > 4 ? 30 : 29)) - 4096)
            return detail::fail(MDB_BAD_VALSIZE);
#endif
        MDB_val k = detail::val(key), v = detail::val(value);
        state_->closeCursors(db.handle);
        const int rc = mdb_put(state_->txn, db.handle, &k, &v, flags);
        if (rc && !(rc == MDB_KEYEXIST && flags == MDB_NOOVERWRITE))
            return detail::fail(rc);
        return !rc;
    }

    Result<bool> remove(Dbi db, View key, MDB_val* value)
    {
        if (const auto e = check(db))
            return detail::fail(e);
        MDB_val k = detail::val(key);
        state_->closeCursors(db.handle);
        const int rc = mdb_del(state_->txn, db.handle, &k, value);
        if (rc && rc != MDB_NOTFOUND)
            return detail::fail(rc);
        return !rc;
    }
};

// An open environment: one file with one unnamed and any number of named databases. Move-only.
// Many threads can use it at once, except to resize() or move it. If it is destroyed before its
// transactions, the file closes with the last of them. A moved-from Env gives std::errc::invalid_argument.
class Env {
public:
    Env(Env&&) noexcept = default;
    Env& operator=(Env&&) noexcept = default;

    // Opens, or creates, the database in the folder `path`, which must exist (see Options::noSubdir).
    // Errors: the system's, e.g. std::errc::no_such_file_or_directory; device_or_resource_busy (already
    // open in this process: C would break its locks); invalid (not an LMDB file); version_mismatch
    // (e.g. a file of LMDB 0.9). LMDB trusts the file: do not open one from an untrusted source.
    static Result<Env> open(const std::filesystem::path& path, const Options& options = {})
    {
        if (path.empty()) // C would open "/data.mdb"
            return detail::fail(std::errc::no_such_file_or_directory, "the path is empty");
        if (path.native().find(std::filesystem::path::value_type()) != std::filesystem::path::string_type::npos)
            return detail::fail(EINVAL); // C would cut it there
        if (options.maxDbs > INT_MAX / 128) // C keeps the size of its tables, up to 61 bytes each, in an int
            return detail::fail(EINVAL);
#ifdef _WIN32
        std::string name; // C takes UTF-8 on Windows
        try {
            const auto u8 = path.u8string();
            name.assign(reinterpret_cast<const char*>(u8.data()), u8.size());
        } catch (const std::system_error& e) { // not valid UTF-16
            return detail::fail(e.code());
        }
#else
        const std::string& name = path.native();
#endif
        std::error_code ec;
        auto s = std::make_shared<shared::EnvState>();
        s->data = std::filesystem::absolute(options.noSubdir ? path : path / "data.mdb", ec);
        if (ec)
            return detail::fail(ec);

        shared::OpenEnvs& all = shared::openEnvs();
        const std::lock_guard<std::mutex> lock(all.mutex);
        for (const shared::EnvState* other : all.list)
            if (std::filesystem::equivalent(other->data, s->data, ec))
                return detail::fail(std::errc::device_or_resource_busy, "already open in this process");
        all.list.push_back(s.get());

        // MDB_NOTLS: a read transaction belongs to its object, not to the thread that began it.
        unsigned flags = MDB_NOTLS;
        flags |= options.readOnly ? MDB_RDONLY : 0;
        flags |= options.noSubdir ? MDB_NOSUBDIR : 0;
        flags |= options.sync == Sync::None ? MDB_NOSYNC : options.sync == Sync::NoMeta ? MDB_NOMETASYNC : 0;
        int rc = mdb_env_create(&s->env);
        if (!rc && options.mapSize)
            rc = mdb_env_set_mapsize(s->env, options.mapSize);
        if (!rc)
            rc = mdb_env_set_maxdbs(s->env, options.maxDbs);
        if (!rc)
            rc = mdb_env_set_maxreaders(s->env, options.maxReaders);
        if (!rc)
            rc = mdb_env_open(s->env, name.c_str(), flags, static_cast<mdb_mode_t>(options.mode));
#ifdef _WIN32
        s->fileMap = options.readOnly;
        if (!rc && options.readOnly)
            rc = s->resize(s->info().me_mapsize); // maps it again, only to know what is in the map
#endif
        if (rc)
            return detail::fail(rc);
        return Env(std::move(s));
    }

    // Errors: readers_full (Options::maxReaders), map_resized (another process has grown the database over
    // mapSize(), or on Windows with Options::readOnly has made the file longer: resize(0)), panic.
    Result<ReadTxn> beginRead() const
    {
        auto t = detail::begin(state_, false);
        if (!t)
            return unexpected<Error>(std::move(t.error()));
        return ReadTxn(std::move(*t));
    }

    // Waits until no other thread or process has a write transaction.
    // Errors: resource_deadlock_would_occur (this thread has one already), is_readonly, map_resized, panic.
    Result<WriteTxn> beginWrite() const
    {
        auto t = detail::begin(state_, true);
        if (!t)
            return unexpected<Error>(std::move(t.error()));
        return WriteTxn(std::move(*t));
    }

    // Open a database in a short transaction of their own; transactions begun later can use it. Errors:
    // resource_deadlock_would_occur (this thread has a write transaction: open databases before it),
    // incompatible (made elsewhere with MDB_INTEGERKEY, MDB_INTEGERDUP or MDB_DUPFIXED, where C reads past
    // the end of a key or value of a wrong size; or `name` is an ordinary key), dbs_full (Options::maxDbs).
    Result<Dbi> mainDb() const { return openDbi(nullptr, 0); } // the unnamed one; it holds the names of the others
    Result<Dbi> openDb(const std::string& name) const { return openDbi(&name, 0); } // notfound if there is none

    // Opens the database or creates it. Waits like beginWrite(). Also incompatible if it exists with other `keys`.
    Result<Dbi> createDb(const std::string& name, Keys keys = Keys::Unique) const
    {
        return openDbi(&name, MDB_CREATE | (keys == Keys::Duplicates ? MDB_DUPSORT : 0));
    }

    // Waits until everything committed is on the disk; needed only with Sync::NoMeta and Sync::None.
    Result<void> sync() const
    {
        if (!state_ || !state_->env)
            return detail::fail(state_ ? MDB_PANIC : EINVAL);
        const int rc = mdb_env_sync(state_->env, 1);
        return rc ? Result<void>(detail::fail(rc)) : Result<void>();
    }

    // Changes the size of the map, e.g. env.resize(env.mapSize() * 2) after map_full. Never below the space in
    // use; 0 takes the size another process has set. Errors: device_or_resource_busy while any transaction is
    // open (C would crash), and the system's when the new map does not fit: then the Env is closed, because C
    // has dropped the old map, and every later call gives panic.
    Result<void> resize(std::size_t mapSize)
    {
        if (!state_ || !state_->env)
            return detail::fail(state_ ? MDB_PANIC : EINVAL);
        int none = 0;
        if (!state_->txns.compare_exchange_strong(none, -1))
            return detail::fail(std::errc::device_or_resource_busy, "end all transactions before resizing");
        int rc;
        {
            const std::lock_guard<std::mutex> lock(shared::openEnvs().mutex);
            rc = state_->resize(mapSize);
        }
        state_->txns = 0;
        return rc ? Result<void>(detail::fail(rc)) : Result<void>();
    }

    // The size of the map in bytes; 0 for a closed or moved-from Env.
    std::size_t mapSize() const noexcept
    {
        return state_ ? state_->info().me_mapsize : 0;
    }

    // The longest key in bytes; it depends on the page size of the database. 0 for a closed or moved-from Env.
    std::size_t maxKeySize() const noexcept
    {
        return state_ && state_->env ? static_cast<std::size_t>(mdb_env_get_maxkeysize(state_->env)) : 0;
    }

private:
    explicit Env(std::shared_ptr<shared::EnvState> s) noexcept : state_(std::move(s)) {}

    Result<Dbi> openDbi(const std::string* name, unsigned flags) const
    {
        if (!state_ || (name && name->find('\0') != std::string::npos)) // C would cut the name there
            return detail::fail(EINVAL);
        // Without this check the thread could wait for createDb of another one, which waits for its transaction.
        if (state_->writer == std::this_thread::get_id())
            return detail::fail(std::errc::resource_deadlock_would_occur, "open databases before the write transaction");
        const std::lock_guard<std::mutex> lock(state_->dbiMutex);
        auto t = detail::begin(state_, (flags & MDB_CREATE) != 0);
        if (!t)
            return unexpected<Error>(std::move(t.error()));
        WriteTxn txn(std::move(*t)); // aborts on every return below: a refused handle must not stay open
        shared::TxnState& s = *txn.state_;
        Dbi db{0, state_->id};
        unsigned found = 0;
        int rc = mdb_dbi_open(s.txn, name ? name->c_str() : nullptr, flags, &db.handle);
        if (!rc)
            rc = mdb_dbi_flags(s.txn, db.handle, &found);
        if (!rc && ((found & (MDB_INTEGERKEY | MDB_INTEGERDUP | MDB_DUPFIXED)) ||
                    ((flags & MDB_CREATE) && ((found ^ flags) & MDB_DUPSORT))))
            rc = MDB_INCOMPATIBLE;
        if (!rc)
            rc = s.end(true);
        if (rc)
            return detail::fail(rc);
        return db;
    }

    std::shared_ptr<shared::EnvState> state_;
};

}} // namespace lmdb::cxx23 or lmdb::cxx17
