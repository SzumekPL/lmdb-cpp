#undef NDEBUG // keep asserts in Release builds
#include <lmdb.hpp>

#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>
#include <type_traits>
#ifdef _MSC_VER
#include <crtdbg.h>
#endif

// The wrapper must behave exactly like the C API, above all on bad input: every check below runs the raw
// calls and the wrapper on two environments with the same content and compares the return code and all
// bytes. A code is an MDB_* value, an errno value or, on Windows, a GetLastError() value.
// Deliberate differences (fixes):
//  1. A missing key is not an error: MDB_NOTFOUND of get, del and the cursor is an empty optional or
//     false, and so is MDB_KEYEXIST of insert (MDB_NOOVERWRITE).
//  2. A second write transaction in one thread: C deadlocks (Linux) or lets both use one transaction
//     (Windows); the wrapper returns resource_deadlock_would_occur. The test never makes that C call.
//  3. Opening one environment twice in a process: C re-creates the locks in use; device_or_resource_busy.
//  4. resize() with a live transaction: C crashes a reader; device_or_resource_busy.
//  5. After a failed resize() C has no map and crashes in the next transaction; the Env closes: panic.
//  6. A cursor used or closed after its transaction: C reads freed memory; bad_txn and nothing.
//  7. After commit(), abort() or a move every call gives bad_txn (Env: EINVAL) instead of a crash.
//  8. A Dbi of another Env: C uses whatever database has that number; EINVAL.
//  9. MDB_INTEGERKEY, MDB_INTEGERDUP and MDB_DUPFIXED databases: C reads past the end of a key or value
//     of a wrong size; the wrapper does not open them (incompatible).
// 10. createDb() with other Keys than the database has: C ignores the flag; incompatible.
// 11. del(key, value) without Keys::Duplicates: C ignores the value and deletes the key; incompatible.
// 12. An empty path: C opens "/data.mdb"; ENOENT. A NUL in a path or name: C cuts it there; EINVAL.
// 13. maxDbs over INT_MAX / 128: C's table size overflows an int; EINVAL.
// 14. commit() in another thread than beginWrite(): C commits but never frees the write lock;
//     operation_not_permitted.
// 15. System errors have the text of the std::error_code: on Windows mdb_strerror returns a dangling pointer.
// 16. next() and prev() after a write in the same transaction: C may repeat or skip entries or fail, with
//     Keys::Duplicates or on the last entry; the wrapper gives the neighbours of the last entry given.
// 17. next() after lowerBound() found nothing, with Keys::Duplicates: C reads past the last entry of the
//     page (deleted entries, or a key that ends outside of the page); std::nullopt.
// 18. A value over 1 GiB on Windows: the commit in C may write past the end of an array; bad_valsize.
// 19. Options::readOnly on Windows: C maps the file only as long as it is. When another process has added pages
//     C crashes in them; map_resized, as if the file had outgrown mapSize.

namespace fs = std::filesystem;
using lmdb::orThrow;
using lmdb::View;

// Writing through a read transaction must not compile.
template <class T, class = void>
struct CanPut : std::false_type {};
template <class T>
struct CanPut<T, std::void_t<decltype(std::declval<T&>().put(lmdb::Dbi(), "k", "v"))>> : std::true_type {};
static_assert(CanPut<lmdb::WriteTxn>::value && !CanPut<lmdb::ReadTxn>::value);

template <class T>
constexpr bool moveOnly = std::is_nothrow_move_constructible_v<T> && std::is_nothrow_move_assignable_v<T> &&
                          !std::is_copy_constructible_v<T> && !std::is_copy_assignable_v<T>;
static_assert(moveOnly<lmdb::Env> && moveOnly<lmdb::ReadTxn> && moveOnly<lmdb::WriteTxn> && moveOnly<lmdb::Cursor>);
static_assert(!std::is_convertible_v<int, View> && !std::is_convertible_v<std::vector<int>, View>);
// A constant array or literal is text; behind a char* or in a buffer nobody knows how much of it is.
static_assert(std::is_convertible_v<const char (&)[8], View> && !std::is_convertible_v<char (&)[8], View>);
static_assert(!std::is_convertible_v<const char*, View> && !std::is_convertible_v<char*, View> &&
              !std::is_convertible_v<std::nullptr_t, View>);

namespace {

int compared = 0, errors = 0;

struct Rng {
    std::uint32_t s;
    std::size_t operator()(std::size_t n)
    {
        s = s * 1664525u + 1013904223u;
        return (s >> 8) % n;
    }
};

std::error_code expected(int rc)
{
    if (rc <= MDB_LAST_ERRCODE)
        return {rc, lmdb::category()};
#ifdef _WIN32
    if (rc != EINVAL && rc != ENOMEM)
        return {rc, std::system_category()};
#endif
    return {rc, std::generic_category()};
}

// The wrapper's result has exactly the error `rc` of C, or succeeds with it.
template <class T>
bool same(int rc, const lmdb::Result<T>& r)
{
    ++compared;
    if (!rc)
        return r.has_value();
    ++errors;
    return !r && r.error().code == expected(rc) && r.error().message == r.error().code.message();
}

// An error that only the wrapper gives: C crashes, hangs or does something else.
template <class T, class E>
bool fails(const lmdb::Result<T>& r, E e)
{
    ++compared, ++errors;
    return !r && r.error().code == e && !r.error().message.empty();
}

MDB_val val(std::string_view s) { return {s.size(), const_cast<char*>(s.empty() ? "" : s.data())}; }
std::string str(const MDB_val& v) { return std::string(static_cast<const char*>(v.mv_data), v.mv_size); }

std::string utf8(const fs::path& p)
{
    const auto u = p.u8string(); // std::u8string since C++20
    return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

const fs::path& root() // a new folder for each run, because two may run at once
{
    static const fs::path p = [] {
        for (int i = 0;; ++i) {
            const fs::path dir = fs::temp_directory_path() / ("lmdb_cpp_test" + std::to_string(i));
            if (fs::create_directory(dir))
                return dir;
        }
    }();
    return p;
}

fs::path folder(const char* name)
{
    fs::create_directories(root() / name);
    return root() / name;
}

lmdb::Options options(std::size_t mapSize = 1 << 20, unsigned maxDbs = 4)
{
    lmdb::Options o;
    o.mapSize = mapSize;
    o.maxDbs = maxDbs;
    o.sync = lmdb::Sync::None; // the test survives no system crash, but it runs much faster
    return o;
}

// The same as lmdb::Env::open in plain C.
struct Raw {
    MDB_env* env = nullptr;
    int rc = 0;

    explicit Raw(const fs::path& p, const lmdb::Options& o = options())
    {
        unsigned flags = MDB_NOTLS | (o.readOnly ? MDB_RDONLY : 0) | (o.noSubdir ? MDB_NOSUBDIR : 0);
        flags |= o.sync == lmdb::Sync::None ? MDB_NOSYNC : o.sync == lmdb::Sync::NoMeta ? MDB_NOMETASYNC : 0;
        assert(!mdb_env_create(&env));
        if (o.mapSize)
            rc = mdb_env_set_mapsize(env, o.mapSize);
        if (!rc)
            rc = mdb_env_set_maxdbs(env, o.maxDbs);
        if (!rc)
            rc = mdb_env_set_maxreaders(env, o.maxReaders);
        if (!rc)
            rc = mdb_env_open(env, utf8(p).c_str(), flags, static_cast<mdb_mode_t>(o.mode));
        MDB_dbi main = 0;
        if (!rc) // C crashes in the unnamed database (number 1) if it was never opened
            assert(!open(nullptr, 0, &main) && main == 1);
    }
    Raw(const Raw&) = delete;
    Raw& operator=(const Raw&) = delete;
    ~Raw() { mdb_env_close(env); }

    MDB_txn* begin(unsigned flags = 0) const
    {
        MDB_txn* t = nullptr;
        assert(!mdb_txn_begin(env, nullptr, flags, &t));
        return t;
    }

    int open(const char* name, unsigned flags, MDB_dbi* dbi) const
    {
        MDB_txn* t = begin(flags & MDB_CREATE ? 0 : MDB_RDONLY);
        if (const int e = mdb_dbi_open(t, name, flags, dbi)) {
            mdb_txn_abort(t);
            return e;
        }
        return mdb_txn_commit(t);
    }
};

void sameOpen(const fs::path& p, const lmdb::Options& o = options())
{
    int rc;
    {
        const Raw raw(p, o);
        rc = raw.rc;
    }
    errno = E2BIG; // stale: must not show up
    assert(same(rc, lmdb::Env::open(p, o)));
}

using Pair = std::pair<std::string, std::string>;

// The order of a database: by key and, with Keys::Duplicates, by value.
struct Less {
    bool dup;
    bool operator()(const Pair& a, const Pair& b) const
    {
        return a.first != b.first ? a.first < b.first : dup && a.second < b.second;
    }
};
using Model = std::set<Pair, Less>;

// A Cursor next to its model, which knows the right entry also after writes, where a C cursor may be wrong (fix 16).
struct TestedCursor {
    lmdb::Cursor ours;
    enum { Start, Entry, End } place = Start;
    Pair last = {}; // the last entry given

    // Moves both, and `raw` if there were no writes. ops: first, last, next, prev, lowerBound.
    bool same(const Model& model, std::size_t op, const std::string& key, MDB_cursor* raw = nullptr)
    {
        static const MDB_cursor_op ops[] = {MDB_FIRST, MDB_LAST, MDB_NEXT, MDB_PREV, MDB_SET_RANGE};
        const auto e = op == 0   ? ours.first()
                       : op == 1 ? ours.last()
                       : op == 2 ? ours.next()
                       : op == 3 ? ours.prev()
                                 : ours.lowerBound(key);
        if (raw && !(op == 2 && place == End)) { // C reads past the last entry there: fix 17
            MDB_val k = val(key), v{};
            const int rc = mdb_cursor_get(raw, &k, &v, ops[op]);
            if (!::same(rc == MDB_NOTFOUND ? 0 : rc, e))
                return false;
            if (e && (e->has_value() != !rc || (!rc && ((*e)->key != str(k) || (*e)->value != str(v)))))
                return false;
        }
        if (op == 4 && key.empty())
            return fails(e, lmdb::errc::bad_valsize);

        const bool back = op == 1 || op == 3;
        auto it = model.end(); // for prev and last: one after the entry
        if (op == 0 || (op == 2 && place == Start))
            it = model.begin();
        else if (op == 2 && place == Entry)
            it = model.upper_bound(last);
        else if (op == 3 && place == Entry)
            it = model.lower_bound(last);
        else if (op == 4)
            it = model.lower_bound({key, ""});
        if (it == (back ? model.begin() : model.end())) {
            if (op == 4)
                place = End;
            return e && !*e;
        }
        if (back)
            --it;
        last = *it;
        place = Entry;
        return e && *e && (*e)->key == last.first && (*e)->value == last.second;
    }
};

// Both databases hold the same entries, walked forward and backward.
void sameContent(MDB_txn* raw, MDB_dbi rawDbi, const lmdb::ReadTxn& ours, lmdb::Dbi db)
{
    for (const bool forward : {true, false}) {
        MDB_cursor* rc = nullptr;
        assert(!mdb_cursor_open(raw, rawDbi, &rc));
        lmdb::Cursor c = orThrow(ours.cursor(db));
        for (bool more = true; more;) {
            MDB_val k{}, v{};
            const int e = mdb_cursor_get(rc, &k, &v, forward ? MDB_NEXT : MDB_PREV);
            const auto entry = orThrow(forward ? c.next() : c.prev());
            more = !e;
            assert((!e || e == MDB_NOTFOUND) && entry.has_value() == more);
            assert(!more || (entry->key == str(k) && entry->value == str(v)));
        }
        mdb_cursor_close(rc);
    }
}

// Random puts, inserts, deletes, reads and cursor moves, many of them invalid, on both sides at once.
void sameOperations(const std::string& name, lmdb::Keys keys, std::uint32_t seed, int steps)
{
    const bool dup = keys == lmdb::Keys::Duplicates;
    const std::string file = "ops_" + name;
    const Raw raw(folder((file + "_c").c_str()), options(8 << 20));
    const lmdb::Env env = orThrow(lmdb::Env::open(folder(file.c_str()), options(8 << 20)));
    const std::size_t maxKey = env.maxKeySize();
    assert(!raw.rc && maxKey == static_cast<std::size_t>(mdb_env_get_maxkeysize(raw.env)));
    MDB_dbi rawDbi = 0;
    assert(!raw.open(name.c_str(), MDB_CREATE | (dup ? MDB_DUPSORT : 0), &rawDbi));
    const lmdb::Dbi db = orThrow(env.createDb(name, keys));

    Model model(Less{dup});
    Rng rnd{seed};
    std::vector<std::string> ks = {"", std::string(maxKey, 'k'), std::string(maxKey + 1, 'k'), std::string(1, '\0'),
                                   std::string("a\0b", 3), "a", "\xff\xff", std::string(100000, 'z')};
    for (int i = 0; i < 200; ++i)
        ks.push_back(std::to_string(rnd(100000)) + std::string(rnd(40), 'x'));
    std::vector<std::string> vs = {"", "v", std::string(maxKey, 'd'), std::string(maxKey + 1, 'd'), std::string(9000, 'o'),
                                   std::string(70000, 'O'), std::string("\0\0", 2)};
    for (int i = 0; i < 20; ++i)
        vs.push_back(std::to_string(rnd(1000)));

    for (int txns = 0; txns < 10; ++txns) {
        MDB_txn* t = raw.begin();
        lmdb::WriteTxn w = orThrow(env.beginWrite());
        const Model before = model;
        TestedCursor cursors[] = {{orThrow(w.cursor(db))}, {orThrow(w.cursor(db))}};
        for (int i = 0; i < steps; ++i) {
            std::string key = ks[rnd(ks.size())], value = vs[rnd(vs.size())];
            TestedCursor& c = cursors[rnd(2)];
            if (rnd(2) && c.place == TestedCursor::Entry) { // at a cursor, or right after it
                key = c.last.first + std::string(rnd(3) / 2, '!');
                value = rnd(2) ? c.last.second : value;
            }
            MDB_val k = val(key), v = val(value);
            const std::size_t op = rnd(12);
            if (op < 4) {
                const auto r = w.put(db, key, value);
                assert(same(mdb_put(t, rawDbi, &k, &v, 0), r));
                if (r && !dup)
                    model.erase({key, ""});
                if (r)
                    model.insert({key, value});
            } else if (op == 4) {
                const int e = mdb_put(t, rawDbi, &k, &v, MDB_NOOVERWRITE);
                const auto r = w.insert(db, key, value);
                assert(same(e == MDB_KEYEXIST ? 0 : e, r) && (!r || *r == !e));
                if (!e)
                    model.insert({key, value});
            } else if (op == 5) {
                const int e = mdb_del(t, rawDbi, &k, nullptr);
                const auto r = w.del(db, key);
                assert(same(e == MDB_NOTFOUND ? 0 : e, r) && (!r || *r == !e));
                model.erase(model.lower_bound({key, ""}), model.lower_bound({key + '\0', ""}));
            } else if (op == 6 && dup) {
                const int e = mdb_del(t, rawDbi, &k, &v);
                const auto r = w.del(db, key, value);
                assert(same(e == MDB_NOTFOUND ? 0 : e, r) && (!r || *r == !e));
                model.erase({key, value});
            } else if (op == 6) {
                assert(fails(w.del(db, key, value), lmdb::errc::incompatible)); // fix 11
            } else if (op == 7) {
                const int e = mdb_get(t, rawDbi, &k, &v);
                const auto r = w.get(db, key);
                assert(same(e == MDB_NOTFOUND ? 0 : e, r) && (!r || r->has_value() == !e) && (e || **r == str(v)));
            } else {
                assert(c.same(model, rnd(5), key));
            }
        }
        sameContent(t, rawDbi, w, db);
        if (txns % 3 == 2) { // dropped, in the wrapper by the destructor
            mdb_txn_abort(t);
            model = before;
        } else {
            assert(same(mdb_txn_commit(t), w.commit()));
        }
    }
    MDB_txn* t = raw.begin(MDB_RDONLY);
    const lmdb::ReadTxn r = orThrow(env.beginRead());
    sameContent(t, rawDbi, r, db);
    MDB_cursor* rc = nullptr;
    assert(!mdb_cursor_open(t, rawDbi, &rc));
    TestedCursor c{orThrow(r.cursor(db))};
    for (int i = 0; i < steps * 10; ++i)
        assert(c.same(model, i < 5 ? 2 : rnd(9) % 5, ks[rnd(ks.size())], rc));
    mdb_cursor_close(rc);
    for (const std::string& key : ks) {
        MDB_val k = val(key), v{};
        const int e = mdb_get(t, rawDbi, &k, &v);
        const auto ours = r.get(db, key);
        assert(same(e == MDB_NOTFOUND ? 0 : e, ours) && (e || **ours == str(v)));
    }
    mdb_txn_abort(t);
}

std::string readFile(const fs::path& p)
{
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

std::streamoff fileLength(const fs::path& p) // fs::file_size may be out of date on MinGW while the file is open
{
    return std::ifstream(p, std::ios::binary | std::ios::ate).tellg();
}

void writeFile(const fs::path& p, const std::string& bytes)
{
    std::ofstream(p, std::ios::binary | std::ios::trunc).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void testErrors()
{
    for (int c = MDB_KEYEXIST; c <= MDB_LAST_ERRCODE; ++c)
        assert(lmdb::category().message(c) == mdb_strerror(c) && make_error_code(static_cast<lmdb::errc>(c)).value() == c);
    assert(lmdb::category().name() == std::string("lmdb") && lmdb::errc::addr_busy == lmdb::errc(MDB_LAST_ERRCODE));
    for (int c : {INT_MIN, MDB_KEYEXIST - 1, MDB_LAST_ERRCODE + 1, 0, 1, INT_MAX})
        assert(lmdb::category().message(c) == "unknown LMDB error");

    const auto e = lmdb::Env::open(root() / "missing");
    try {
        orThrow(lmdb::Env::open(root() / "missing"));
        assert(false);
    } catch (const std::system_error& x) {
        assert(x.code() == e.error().code && x.code() == std::errc::no_such_file_or_directory);
    }
}

void testOpen()
{
    const fs::path dir = folder("open");
    lmdb::Options o = options();
    sameOpen(root() / "missing");
    assert(lmdb::Env::open(root() / "missing").error().code == std::errc::no_such_file_or_directory);
    o.readOnly = true;
    sameOpen(dir, o); // no data.mdb yet
    assert(lmdb::Env::open(dir, o).error().code == std::errc::no_such_file_or_directory);
    o = options();
    o.maxReaders = 0;
    sameOpen(dir, o);
    o = options(SIZE_MAX / 2 + 1); // more than any address space
    sameOpen(folder("open_huge"), o);
    assert(!lmdb::Env::open(folder("open_huge"), o));
    for (const std::size_t size : {std::size_t{0}, std::size_t{1}, std::size_t{4097}, std::size_t{1} << 20}) {
        const std::string name = "open_" + std::to_string(size);
        std::size_t want;
        {
            const Raw raw(folder((name + "_c").c_str()), options(size));
            MDB_envinfo info{};
            assert(!raw.rc && !mdb_env_info(raw.env, &info));
            want = info.me_mapsize;
        }
        assert(orThrow(lmdb::Env::open(folder(name.c_str()), options(size))).mapSize() == want);
    }

    // Files that are not a database, with the path as a folder and as a file.
    sameOpen(dir); // creates it
    const std::string good = readFile(dir / "data.mdb");
    std::string version = good, magic = good;
    for (std::size_t at = 0; (at = good.find("\xDE\xC0\xEF\xBE", at)) != std::string::npos; at += 4)
        ++version[at + 4], ++magic[at];
    assert(version != good);
    const std::string files[] = {"x", std::string(100, '\0'), std::string(8192, '\0'), std::string(8192, 'x'),
                                 good.substr(0, 1), good.substr(0, 60), good.substr(0, 4096), version, magic};
    o = options();
    for (const std::string& bytes : files) {
        for (const bool readOnly : {false, true}) {
            o.readOnly = readOnly;
            o.noSubdir = false;
            writeFile(dir / "data.mdb", bytes);
            sameOpen(dir, o);
            assert(!lmdb::Env::open(dir, o));
            o.noSubdir = true;
            sameOpen(dir / "data.mdb", o);
        }
    }
    writeFile(dir / "data.mdb", version);
    assert(lmdb::Env::open(dir).error().code == lmdb::errc::version_mismatch);
    o = options();
    sameOpen(dir / "data.mdb", o); // a file where a folder should be
    o.noSubdir = true;
    sameOpen(dir, o); // a folder where a file should be

    // Fixes 12 and 13.
    assert(fails(lmdb::Env::open({}), std::errc::no_such_file_or_directory));
    assert(fails(lmdb::Env::open(root() / std::string("open\0x", 6)), std::errc::invalid_argument));
    assert(fails(lmdb::Env::open(dir, options(0, INT_MAX / 128 + 1)), std::errc::invalid_argument));
    assert(fails(lmdb::Env::open(dir, options(0, UINT_MAX)), std::errc::invalid_argument));
    assert(lmdb::Env::open(folder("many_dbs"), options(0, 100000)));

    // Names outside ASCII reach the disk unchanged.
    const fs::path polish = root() / fs::path(L"za\u017C\u00F3\u0142\u0107");
    fs::create_directory(polish);
    assert(lmdb::Env::open(polish) && fs::exists(polish / "data.mdb"));
#ifdef _WIN32
    assert(!lmdb::Env::open(root() / fs::path(std::wstring(1, wchar_t(0xD800))))); // not UTF-16: an error, no exception
#else
    o = options();
    o.mode = 0600;
    assert(lmdb::Env::open(folder("mode"), o));
    assert((fs::status(root() / "mode" / "data.mdb").permissions() & fs::perms(0777)) == fs::perms(0600));
#endif

    // Every Sync keeps the data after a reopen, also a read-only one.
    for (const lmdb::Sync sync : {lmdb::Sync::Full, lmdb::Sync::NoMeta, lmdb::Sync::None}) {
        o = options();
        o.sync = sync;
        const std::string value = std::to_string(static_cast<int>(sync));
        {
            const lmdb::Env env = orThrow(lmdb::Env::open(folder("sync"), o));
            unsigned flags = 0;
            assert(!mdb_env_get_flags(lmdb::shared::openEnvs().list.back()->env, &flags));
            assert((flags & (MDB_NOSYNC | MDB_NOMETASYNC)) == (sync == lmdb::Sync::Full     ? 0u
                                                               : sync == lmdb::Sync::NoMeta ? unsigned{MDB_NOMETASYNC}
                                                                                            : unsigned{MDB_NOSYNC}));
            const lmdb::Dbi db = orThrow(env.mainDb());
            auto w = orThrow(env.beginWrite());
            orThrow(w.put(db, "k", value));
            orThrow(w.commit());
            orThrow(env.sync());
        }
        o.readOnly = true;
        const Raw raw(folder("sync_c"));
        const int e = [&] {
            const Raw ro(folder("sync_c"), o); // the read-only calls of C, for comparison
            MDB_txn* t = nullptr;
            assert(!ro.rc && mdb_txn_begin(ro.env, nullptr, 0, &t) == mdb_env_sync(ro.env, 1));
            return mdb_env_sync(ro.env, 1);
        }();
        const lmdb::Env env = orThrow(lmdb::Env::open(folder("sync"), o));
        assert(*orThrow(orThrow(env.beginRead()).get(orThrow(env.mainDb()), "k")) == value);
        assert(same(e, env.beginWrite()) && same(e, env.sync()) && same(e, env.createDb("x")));
        assert(env.sync().error().code == lmdb::errc::is_readonly);
    }
}

void testNames()
{
    const Raw raw(folder("names_c"), options(1 << 20, 3));
    lmdb::Env env = orThrow(lmdb::Env::open(folder("names"), options(1 << 20, 3)));
    const std::string longest(env.maxKeySize() - 1, 'n'), plain("plain\0", 6), dbName("a\0", 2);
    MDB_dbi d = 0;
    MDB_txn* t = raw.begin();
    MDB_val k = val(plain), v = val("v");
    assert(!mdb_put(t, 1, &k, &v, 0) && !mdb_txn_commit(t));
    const lmdb::Dbi main = orThrow(env.mainDb());
    {
        auto w = orThrow(env.beginWrite());
        orThrow(w.put(main, plain, "v"));
        orThrow(w.commit());
    }

    const auto sameName = [&](const std::string& name, bool create) {
        const int rc = raw.open(name.c_str(), create ? MDB_CREATE : 0, &d);
        assert(same(rc, create ? env.createDb(name) : env.openDb(name)));
        return rc;
    };
    assert(sameName("missing", false) == MDB_NOTFOUND);
    assert(sameName("plain", false) == MDB_INCOMPATIBLE && sameName("plain", true) == MDB_INCOMPATIBLE);
    assert(sameName(longest + "n", true) == MDB_BAD_VALSIZE);
    assert(sameName("a", true) == 0 && sameName("a", false) == 0 && sameName("", true) == 0);
    assert(orThrow(env.openDb("a")).handle == orThrow(env.createDb("a")).handle);
    assert(sameName(longest, true) == 0 && sameName(longest, false) == 0);
    assert(sameName("one too many", true) == MDB_DBS_FULL && sameName("one too many", false) == MDB_DBS_FULL);
    assert(fails(env.createDb("a", lmdb::Keys::Duplicates), lmdb::errc::incompatible)); // fix 10
    assert(fails(env.openDb(dbName), std::errc::invalid_argument));                     // fix 12

    // The unnamed database holds the names: they can be read, but not written.
    t = raw.begin();
    auto w = orThrow(env.beginWrite());
    k = val(dbName);
    assert(same(mdb_get(t, 1, &k, &v), w.get(main, dbName)));
    v = val("v");
    assert(same(mdb_put(t, 1, &k, &v, 0), w.put(main, dbName, "v")));
    assert(same(mdb_del(t, 1, &k, nullptr), w.del(main, dbName)));
    mdb_txn_abort(t);
}

// Fix 9, and a refused database must not take one of the maxDbs places.
void testForeign()
{
    const fs::path dir = folder("foreign");
    {
        const Raw raw(dir, options(1 << 20, 10));
        MDB_dbi d = 0;
        assert(!raw.open("intkey", MDB_CREATE | MDB_INTEGERKEY, &d));
        assert(!raw.open("dupfixed", MDB_CREATE | MDB_DUPSORT | MDB_DUPFIXED, &d));
        assert(!raw.open("intdup", MDB_CREATE | MDB_DUPSORT | MDB_INTEGERDUP, &d));
        assert(!raw.open("reverse", MDB_CREATE | MDB_REVERSEKEY, &d));
    }
    const lmdb::Env env = orThrow(lmdb::Env::open(dir, options(1 << 20, 1)));
    for (const char* name : {"intkey", "dupfixed", "intdup"})
        assert(fails(env.openDb(name), lmdb::errc::incompatible) && fails(env.createDb(name), lmdb::errc::incompatible));
    assert(env.openDb("reverse"));

    const fs::path mainDir = folder("foreign_main");
    {
        const Raw raw(mainDir);
        MDB_dbi d = 0;
        assert(!raw.open(nullptr, MDB_CREATE | MDB_INTEGERKEY, &d));
    }
    const lmdb::Env intMain = orThrow(lmdb::Env::open(mainDir));
    assert(fails(intMain.mainDb(), lmdb::errc::incompatible));
}

// map_full, and growing the map after it.
void testMapFull()
{
    const std::size_t size = 256 << 10;
    const Raw raw(folder("full_c"), options(size));
    lmdb::Env env = orThrow(lmdb::Env::open(folder("full"), options(size)));
    const lmdb::Dbi db = orThrow(env.mainDb());
    const auto sameSize = [&] {
        MDB_envinfo info{};
        assert(!mdb_env_info(raw.env, &info));
        return info.me_mapsize == env.mapSize();
    };
    const std::string value(1000, 'v');
    const int items = 1000;

    int stored = 0;
    MDB_txn* t = raw.begin();
    auto w = orThrow(env.beginWrite());
    for (int rc = 0; !rc; ++stored) {
        const std::string key = std::to_string(stored);
        MDB_val k = val(key), v = val(value);
        rc = mdb_put(t, 1, &k, &v, 0);
        assert(same(rc, w.put(db, key, value)) && (!rc || rc == MDB_MAP_FULL) && stored < items);
    }
    MDB_val k = val("0"), v = val(value);
    assert(same(mdb_put(t, 1, &k, &v, 0), w.put(db, "0", value))); // bad_txn from now on
    assert(same(mdb_get(t, 1, &k, &v), w.get(db, "0")));
    assert(w.get(db, "0").error().code == lmdb::errc::bad_txn);
    assert(fails(env.resize(size * 8), std::errc::device_or_resource_busy)); // fix 4
    assert(same(mdb_txn_commit(t), w.commit()));
    assert(fails(w.commit(), lmdb::errc::bad_txn)); // the failed commit has ended it

    assert(same(mdb_env_set_mapsize(raw.env, size * 8), env.resize(size * 8)) && sameSize());
    t = raw.begin();
    w = orThrow(env.beginWrite());
    for (int i = 0; i < items; ++i) {
        const std::string key = std::to_string(i);
        k = val(key), v = val(value);
        assert(same(mdb_put(t, 1, &k, &v, 0), w.put(db, key, value)));
    }
    assert(same(mdb_txn_commit(t), w.commit()));
    assert(same(mdb_env_set_mapsize(raw.env, 1), env.resize(1)) && sameSize() && env.mapSize() > size); // the space in use
    assert(same(mdb_env_set_mapsize(raw.env, 0), env.resize(0)) && sameSize());
    t = raw.begin(MDB_RDONLY);
    {
        const auto r = orThrow(env.beginRead());
        sameContent(t, 1, r, db);
        assert(fails(env.resize(size * 16), std::errc::device_or_resource_busy)); // fix 4: C lets this one through
    }
    mdb_txn_abort(t);

    // Fix 5. C has dropped the old map: nothing but mdb_env_close is safe now.
    assert(same(mdb_env_set_mapsize(raw.env, SIZE_MAX / 2 + 1), env.resize(SIZE_MAX / 2 + 1)) && !env.resize(size));
    assert(fails(env.beginRead(), lmdb::errc::panic) && fails(env.beginWrite(), lmdb::errc::panic));
    assert(fails(env.sync(), lmdb::errc::panic) && fails(env.mainDb(), lmdb::errc::panic));
    assert(env.mapSize() == 0 && env.maxKeySize() == 0);
    env = orThrow(lmdb::Env::open(folder("full"), options(0))); // and it can be opened again
    assert(*orThrow(orThrow(env.beginRead()).get(orThrow(env.mainDb()), "999")) == value);
}

void testReaders()
{
    lmdb::Options o = options();
    o.maxReaders = 2;
    const Raw raw(folder("readers_c"), o);
    const lmdb::Env env = orThrow(lmdb::Env::open(folder("readers"), o));
    for (int round = 0; round < 3; ++round) { // the places are free again after each round
        MDB_txn *t[2] = {raw.begin(MDB_RDONLY), raw.begin(MDB_RDONLY)}, *none = nullptr;
        const lmdb::ReadTxn a = orThrow(env.beginRead()), b = orThrow(env.beginRead());
        const int rc = mdb_txn_begin(raw.env, nullptr, MDB_RDONLY, &none);
        assert(rc == MDB_READERS_FULL && same(rc, env.beginRead()));
        mdb_txn_abort(t[0]);
        mdb_txn_abort(t[1]);
    }
    lmdb::ReadTxn r = orThrow(env.beginRead());
    for (int i = 0; i < 5; ++i)
        r = orThrow(env.beginRead()); // ends the old one: there are only two places
}

void testViews()
{
    const struct {
        char text[3];
        char next;
    } noNul = {{'a', 'b', 'c'}, 'X'};
    const char padded[8] = "abc";
    assert(View(noNul.text) == "abc" && View(noNul.text).size() == 3); // not read past its end
    assert(View("a\0b").size() == 3 && View("a\0b") == std::string("a\0b", 3)); // a NUL inside is data,
    assert(View("abc").size() == 3 && View("").empty() && View("a\0").size() == 2); // one at the end is not
    assert(View(padded).size() == 7 && View(std::string_view(padded)).size() == 3);

    const lmdb::Env env = orThrow(lmdb::Env::open(folder("views"), options()));
    const lmdb::Dbi db = orThrow(env.mainDb());
    auto w = orThrow(env.beginWrite());
    const std::vector<std::uint8_t> bytes = {0, 255, 7};
    const std::array<std::uint8_t, 2> array = {1, 2};
    const std::string text = "text";
    orThrow(w.put(db, bytes, array));
    orThrow(w.put(db, text, std::string_view(text)));
    orThrow(w.put(db, "literal", lmdb::span<const std::uint8_t>(bytes)));
    orThrow(w.put(db, "empty", View()));
    orThrow(w.put(db, "empty too", std::vector<std::uint8_t>()));
    const auto back = orThrow(w.get(db, "literal"))->bytes();
    assert(std::vector<std::uint8_t>(back.begin(), back.end()) == bytes);
    assert(*orThrow(w.get(db, View(bytes))) == std::string("\1\2") && *orThrow(w.get(db, "text")) == "text");
    assert(orThrow(w.get(db, "empty"))->empty() && orThrow(w.get(db, "empty too"))->empty() && !orThrow(w.get(db, "no")));

    if constexpr (sizeof(std::size_t) > 4) { // over MAXDATASIZE; C looks at the size only
        const std::string_view big(text.data(), static_cast<std::size_t>(std::uint64_t{1} << 32));
        const Raw raw(folder("views_c"));
        MDB_txn* t = raw.begin();
        MDB_val k = val("k"), v = val(big);
        assert(same(mdb_put(t, 1, &k, &v, 0), w.put(db, "k", big)) && same(mdb_put(t, 1, &v, &k, 0), w.put(db, big, "k")));
        mdb_txn_abort(t);
#ifdef _WIN32
        assert(fails(w.put(db, "k", big.substr(0, (std::size_t{1} << 30) - 4095)), lmdb::errc::bad_valsize)); // fix 18
#endif
    }
    orThrow(w.put(db, "k", "v")); // bad_valsize does not break the transaction
    orThrow(w.commit());
}

// Deleting entries on the way, by the cursor's own Views and seen by that cursor.
void testDeleteWhileWalking()
{
    const lmdb::Env env = orThrow(lmdb::Env::open(folder("walk"), options(1 << 20, 2)));
    const lmdb::Dbi unique = orThrow(env.createDb("u")), dups = orThrow(env.createDb("d", lmdb::Keys::Duplicates));
    const int items = 3000;
    for (const lmdb::Dbi db : {dups, unique}) {
        const bool dup = db.handle == dups.handle;
        auto w = orThrow(env.beginWrite());
        std::vector<std::string> left; // key + value of the entries that stay
        for (int i = 0; i < items; ++i)
            orThrow(w.put(db, std::to_string(dup ? i % 7 : i), std::to_string(i) + std::string(20, 'v')));
        int seen = 0;
        lmdb::Cursor c = orThrow(w.cursor(db));
        for (auto e = orThrow(c.first()); e; e = orThrow(c.next()), ++seen) {
            if (seen % 3)
                assert(orThrow(dup ? w.del(db, e->key, e->value) : w.del(db, e->key)));
            else
                left.push_back(std::string(e->key) + std::string(e->value));
        }
        assert(seen == items);
        std::size_t at = 0;
        for (auto e = orThrow(c.first()); e; e = orThrow(c.next()), ++at)
            assert(left.at(at) == std::string(e->key) + std::string(e->value));
        assert(at == left.size());
    }
}

// Fix 17: C gives the deleted key "z" here, or whatever bytes are where it was.
void testPastTheEnd()
{
    const lmdb::Env env = orThrow(lmdb::Env::open(folder("past"), options()));
    const lmdb::Dbi db = orThrow(env.createDb("d", lmdb::Keys::Duplicates));
    auto w = orThrow(env.beginWrite());
    for (const std::string key : {"a", "z"})
        for (const std::string value : {"1", "2"})
            orThrow(w.put(db, key, value));
    orThrow(w.del(db, "z"));
    orThrow(w.commit());
    const auto r = orThrow(env.beginRead());
    auto c = orThrow(r.cursor(db));
    assert(orThrow(c.first()) && !orThrow(c.lowerBound("b")) && !orThrow(c.next()) && !orThrow(c.next()));
    assert(orThrow(c.prev())->value == "2" && !orThrow(c.next()) && orThrow(c.prev())->value == "1");
}

void testMisuse()
{
    const fs::path dir = folder("misuse");
    const auto deadlock = std::errc::resource_deadlock_would_occur;
    const auto busy = std::errc::device_or_resource_busy;
    std::optional<lmdb::Env> env = orThrow(lmdb::Env::open(dir, options()));
    const lmdb::Dbi db = orThrow(env->mainDb());

    // Fix 3, under every name of the same file.
    lmdb::Options file = options();
    file.noSubdir = true;
    assert(fails(lmdb::Env::open(dir), busy) && fails(lmdb::Env::open(dir / ".." / "misuse" / "."), busy));
    assert(fails(lmdb::Env::open(dir / "data.mdb", file), busy));
    const fs::path cwd = fs::current_path();
    fs::current_path(root());
    assert(fails(lmdb::Env::open("misuse"), busy));
    fs::current_path(cwd);

    // Fix 2, with every call that would need a second write transaction.
    lmdb::WriteTxn w = orThrow(env->beginWrite());
    assert(fails(env->beginWrite(), deadlock) && fails(env->createDb("x"), deadlock));
    assert(fails(env->openDb("x"), deadlock) && fails(env->mainDb(), deadlock));
    orThrow(w.put(db, "k", "v"));
    assert(!orThrow(orThrow(env->beginRead()).get(db, "k"))); // reading next to it is fine: the old snapshot
    std::thread([&] { assert(fails(w.commit(), std::errc::operation_not_permitted)); }).join(); // fix 14
    orThrow(w.commit());
    assert(*orThrow(orThrow(env->beginRead()).get(db, "k")) == "v");

    // Fix 7: after commit, abort and a move.
    const auto dead = [&](lmdb::WriteTxn& t) {
        return fails(t.get(db, "k"), lmdb::errc::bad_txn) && fails(t.cursor(db), lmdb::errc::bad_txn) &&
               fails(t.put(db, "k", "v"), lmdb::errc::bad_txn) && fails(t.insert(db, "k", "v"), lmdb::errc::bad_txn) &&
               fails(t.del(db, "k"), lmdb::errc::bad_txn) && fails(t.del(db, "k", "v"), lmdb::errc::bad_txn) &&
               fails(t.commit(), lmdb::errc::bad_txn);
    };
    assert(dead(w));
    w = orThrow(env->beginWrite());
    orThrow(w.put(db, "k", "lost"));
    lmdb::WriteTxn moved = std::move(w);
    assert(dead(w) && *orThrow(moved.get(db, "k")) == "lost");
    moved.abort();
    moved.abort();
    assert(dead(moved));
    w = orThrow(env->beginWrite());
    orThrow(w.put(db, "k", "lost"));
    w.abort();
    w = orThrow(env->beginWrite());
    assert(*orThrow(w.get(db, "k")) == "v");
    w.abort();

    // Fix 8: a Dbi that is not of this Env, or is younger than the transaction (EINVAL in C too).
    const lmdb::Env other = orThrow(lmdb::Env::open(folder("misuse_other"), options()));
    const lmdb::Dbi foreign = orThrow(other.createDb("same number"));
    std::optional<lmdb::ReadTxn> old = orThrow(env->beginRead());
    const lmdb::Dbi young = orThrow(env->createDb("same number"));
    assert(foreign.handle == young.handle && foreign.env != young.env);
    for (const lmdb::Dbi bad : {foreign, lmdb::Dbi(), young}) {
        assert(fails(old->get(bad, "k"), std::errc::invalid_argument) && fails(old->cursor(bad), std::errc::invalid_argument));
        if (bad.env != db.env) {
            auto t = orThrow(env->beginWrite());
            assert(fails(t.put(bad, "k", "v"), std::errc::invalid_argument) && fails(t.del(bad, "k"), std::errc::invalid_argument));
        }
    }
    old.reset();

    // Fix 6: cursors that live longer than their transaction, one that does not, and a moved one.
    std::optional<lmdb::ReadTxn> r = orThrow(env->beginRead());
    lmdb::Cursor inRead = orThrow(r->cursor(db)), closed = orThrow(r->cursor(db));
    assert(orThrow(inRead.first())->key == "k");
    closed = orThrow(r->cursor(db));
    r.reset();
    assert(fails(inRead.next(), lmdb::errc::bad_txn) && fails(closed.lowerBound("k"), lmdb::errc::bad_txn));
    for (const bool commit : {true, false}) {
        w = orThrow(env->beginWrite());
        std::vector<lmdb::Cursor> many;
        for (int i = 0; i < 20; ++i)
            many.push_back(orThrow(w.cursor(db)));
        many.erase(many.begin() + 3, many.begin() + 9);
        lmdb::Cursor last = std::move(many.back());
        assert(fails(many.back().first(), lmdb::errc::bad_txn) && orThrow(last.first())->value == "v");
        if (commit)
            orThrow(w.commit());
        else
            w.abort();
        assert(fails(last.first(), lmdb::errc::bad_txn) && fails(many.front().last(), lmdb::errc::bad_txn));
    }

    // An Env destroyed before its transaction: the file closes with the transaction.
    std::optional<lmdb::ReadTxn> late = orThrow(env->beginRead());
    std::optional<lmdb::Cursor> lateCursor = orThrow(late->cursor(db));
    lmdb::Env movedEnv = std::move(*env);
    assert(fails(env->beginRead(), std::errc::invalid_argument) && fails(env->beginWrite(), std::errc::invalid_argument));
    assert(fails(env->mainDb(), std::errc::invalid_argument) && fails(env->sync(), std::errc::invalid_argument));
    assert(fails(env->resize(0), std::errc::invalid_argument) && !env->mapSize() && !env->maxKeySize());
    env.reset();
    {
        const lmdb::Env end = std::move(movedEnv);
    }
    assert(*orThrow(late->get(db, "k")) == "v" && fails(lmdb::Env::open(dir), busy));
    late.reset();
    assert(fails(lateCursor->first(), lmdb::errc::bad_txn));
    env = orThrow(lmdb::Env::open(dir)); // free again
    assert(*orThrow(orThrow(env->beginRead()).get(orThrow(env->mainDb()), "k")) == "v");
    assert(fails(orThrow(env->beginRead()).get(db, "k"), std::errc::invalid_argument)); // fix 8: db is of the old Env
}

// Writers in many threads, readers next to them, and databases opened from all of them.
void testThreads()
{
    const lmdb::Env env = orThrow(lmdb::Env::open(folder("threads"), options(1 << 20, 20)));
    const lmdb::Dbi db = orThrow(env.mainDb());
    const int threads = 8, rounds = 30;
    std::vector<std::thread> all;
    for (int id = 0; id < threads; ++id)
        all.emplace_back([&, id] {
            const lmdb::Dbi own = orThrow(env.createDb("own" + std::to_string(id)));
            const lmdb::Dbi common = orThrow(env.createDb("common"));
            for (int i = 0; i < rounds; ++i) {
                auto w = orThrow(env.beginWrite());
                const auto old = orThrow(w.get(common, "sum"));
                orThrow(w.put(common, "sum", std::to_string(1 + (old ? std::stoi(std::string(*old)) : 0))));
                orThrow(w.put(own, "last", std::to_string(i)));
                orThrow(w.commit());
                assert(*orThrow(orThrow(env.beginRead()).get(own, "last")) == std::to_string(i));
            }
        });
    for (std::thread& t : all)
        t.join();
    const auto r = orThrow(env.beginRead());
    assert(*orThrow(r.get(orThrow(env.openDb("common")), "sum")) == std::to_string(threads * rounds));
    auto c = orThrow(r.cursor(db));
    int names = 0;
    while (orThrow(c.next()))
        ++names;
    assert(names == threads + 1);
}

// Without the locks of the wrapper C gives one number to two databases, and the same path opens twice.
void testOpenInThreads()
{
    const fs::path dir = folder("open_in_threads");
    const int threads = 4, names = 40;
    {
        const lmdb::Env env = orThrow(lmdb::Env::open(dir, options(1 << 20, names)));
        for (int i = 0; i < names; ++i)
            orThrow(env.createDb("db" + std::to_string(i)));
    }
    const auto together = [](int n, const auto& f) { // f(0) ... f(n - 1), started at the same moment
        std::atomic<int> ready{0};
        std::vector<std::thread> all;
        for (int id = 0; id < n; ++id)
            all.emplace_back([&, id] {
                for (++ready; ready < n;) {
                }
                f(id);
            });
        for (std::thread& t : all)
            t.join();
    };
    for (int round = 0; round < 50; ++round) {
        const lmdb::Env env = orThrow(lmdb::Env::open(dir, options(1 << 20, names)));
        std::array<std::array<MDB_dbi, names>, threads> handles{};
        together(threads, [&](std::size_t id) {
            for (std::size_t j = 0; j < names; ++j) {
                const std::size_t i = (j * 7 + id * 13) % names; // each thread in another order
                handles[id][i] = orThrow(env.openDb("db" + std::to_string(i))).handle;
            }
        });
        assert(std::set<MDB_dbi>(handles[0].begin(), handles[0].end()).size() == names);
        for (const auto& h : handles)
            assert(h == handles[0]);
    }
    for (int round = 0; round < 200; ++round) {
        std::array<std::optional<lmdb::Result<lmdb::Env>>, threads> envs;
        together(threads, [&](std::size_t id) { envs[id] = lmdb::Env::open(dir, options()); });
        int opened = 0;
        for (const auto& e : envs)
            opened += e->has_value() || !fails(*e, std::errc::device_or_resource_busy);
        assert(opened == 1);
    }
}

// What another process does in the two tests below: puts the keys from ... to - 1 in one transaction.
int grow(const fs::path& dir, int mapMiB, int from, int to, int valueSize)
{
    const lmdb::Env env = orThrow(lmdb::Env::open(dir, options(static_cast<std::size_t>(mapMiB) << 20)));
    const lmdb::Dbi db = orThrow(env.mainDb());
    auto w = orThrow(env.beginWrite());
    for (int i = from; i < to; ++i)
        orThrow(w.put(db, std::to_string(i), std::string(static_cast<std::size_t>(valueSize), 'v')));
    orThrow(w.commit());
    return 0;
}

// The same in a new process of this program, `self`.
void growElsewhere(const std::string& self, const fs::path& dir, int mapMiB, int from, int to, int valueSize)
{
    std::string command = '"' + self + "\" \"" + dir.string() + '"';
    for (const int arg : {mapMiB, from, to, valueSize})
        command += ' ' + std::to_string(arg);
#ifdef _WIN32
    command = '"' + command + '"'; // cmd.exe removes the outer quotes
#endif
    assert(std::system(command.c_str()) == 0);
}

#ifdef _WIN32
const bool readOnlyMapsFile = true; // fix 19
#else
const bool readOnlyMapsFile = false;
#endif

// map_resized, and resize(0) helps.
void outgrown(lmdb::Env& env)
{
    assert(fails(env.beginRead(), lmdb::errc::map_resized) && fails(env.mainDb(), lmdb::errc::map_resized));
    orThrow(env.resize(0));
}

// Another process adds entries: first inside the map of this one, then beyond it.
void testOtherProcess(const std::string& self)
{
    for (const bool readOnly : {false, true}) {
        const fs::path dir = folder(readOnly ? "grown_read_only" : "grown");
        grow(dir, 4, 0, 1, 1000);
        lmdb::Options o = options(4 << 20);
        o.readOnly = readOnly;
        lmdb::Env env = orThrow(lmdb::Env::open(dir, o));
        const lmdb::Dbi db = orThrow(env.mainDb());
        int entries = 1;
        for (const int mapMiB : {4, 16}) {
            const int more = entries + mapMiB * 300; // about a third of the map
            growElsewhere(self, dir, mapMiB, entries, more, 1000);
            entries = more;
            if (mapMiB > 4 || (readOnly && readOnlyMapsFile))
                outgrown(env);
            const auto r = orThrow(env.beginRead());
            auto c = orThrow(r.cursor(db));
            int seen = 0;
            for (auto e = orThrow(c.first()); e; e = orThrow(c.next()), ++seen)
                assert(e->value == std::string(1000, 'v'));
            assert(seen == entries);
        }

        // A commit that does not make the file longer is seen without a resize.
        int fitted = 0;
        for (int size = 1; size <= 8; ++size) {
            const auto length = fileLength(dir / "data.mdb");
            growElsewhere(self, dir, 16, 0, 1, size);
            if (fileLength(dir / "data.mdb") == length)
                ++fitted;
            else if (readOnly && readOnlyMapsFile)
                outgrown(env);
            assert(orThrow(orThrow(env.beginRead()).get(db, "0"))->size() == static_cast<std::size_t>(size));
        }
        assert(fitted > 0);

        if (readOnly && readOnlyMapsFile) { // a writer that has made the file longer does not stop readers before it commits
            orThrow(env.resize(0));
            const Raw raw(dir, options(16 << 20)); // in this process: harmless on Windows, where only this test needs it
            const auto length = fileLength(dir / "data.mdb");
            MDB_txn* t = raw.begin();
            const std::string big(2 << 20, 'v');
            MDB_val k = val("0"), v = val(big);
            assert(!mdb_put(t, 1, &k, &v, 0) && fileLength(dir / "data.mdb") > length);
            assert(orThrow(orThrow(env.beginRead()).get(db, "0"))->size() == 8);
            assert(!mdb_txn_commit(t));
            outgrown(env);
            assert(orThrow(orThrow(env.beginRead()).get(db, "0"))->size() == big.size());
        }
    }
}

// A file that ends before its last page, as LMDB leaves it on Linux: pages freed by the transaction that allocated
// them are not written. Using them later makes the file longer, but the number of the last page stays.
void testShortFile(const std::string& self)
{
    const fs::path dir = folder("short"), data = dir / "data.mdb";
    {
        const lmdb::Env env = orThrow(lmdb::Env::open(dir, options(4 << 20)));
        const lmdb::Dbi db = orThrow(env.mainDb());
        for (int i = 0; i < 10; ++i) { // the commits around it let C use the free pages again
            auto w = orThrow(env.beginWrite());
            orThrow(w.put(db, "small", std::to_string(i)));
            if (i == 5) {
                orThrow(w.put(db, "big", std::string(1 << 20, 'b')));
                assert(orThrow(w.del(db, "big")));
            }
            orThrow(w.commit());
        }
    }
    fs::resize_file(data, (readFile(data).find_last_not_of('\0') / 65536 + 1) * 65536);
    lmdb::Options o = options(4 << 20);
    o.readOnly = true;
    lmdb::Env env = orThrow(lmdb::Env::open(dir, o));
    const lmdb::Dbi db = orThrow(env.mainDb());
    const auto lastPage = [&] {
        MDB_envinfo info{};
        assert(!mdb_env_info(lmdb::shared::openEnvs().list.back()->env, &info));
        return info.me_last_pgno;
    };
    const auto before = lastPage();
    growElsewhere(self, dir, 4, 0, 1, 1 << 19);
    assert(lastPage() == before);
    if (readOnlyMapsFile)
        outgrown(env);
    assert(*orThrow(orThrow(env.beginRead()).get(db, "0")) == std::string(1 << 19, 'v'));
}

} // namespace

int main(int argc, char** argv)
{
#ifdef _MSC_VER // a failed assert prints and exits instead of opening a dialog
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif
    if (argc == 6)
        return grow(argv[1], std::stoi(argv[2]), std::stoi(argv[3]), std::stoi(argv[4]), std::stoi(argv[5]));

    testErrors();
    testOpen();
    testNames();
    testForeign();
    testMapFull();
    testReaders();
    testViews();
    testDeleteWhileWalking();
    testPastTheEnd();
    testMisuse();
    testThreads();
    testOpenInThreads();
    testOtherProcess(argv[0]);
    testShortFile(argv[0]);
    for (std::uint32_t seed = 1; seed <= 4; ++seed) {
        sameOperations("unique" + std::to_string(seed), lmdb::Keys::Unique, seed, 300);
        sameOperations("dups" + std::to_string(seed), lmdb::Keys::Duplicates, seed + 100, 300);
    }

    fs::remove_all(root());
    std::printf("ok: %d comparisons, %d of them errors\n", compared, errors);
}
