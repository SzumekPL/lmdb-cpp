<p align="center">
  <img width="439" src="docs/logo.svg" alt="lmdb-cpp: lmdb for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-ef4444?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/LMDB-1.0.2-fbbf24?style=flat-square" alt="LMDB 1.0.2">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 26 lines in C, 7 with lmdb-cpp">

**The LMDB you know, without the pain of C.**

A small C++17/C++23 wrapper for [LMDB](https://www.symas.com/lmdb) 1.0.2, a C library with a transactional key–value database in one memory-mapped file.

- **Easy:** keys and values are plain strings or bytes.
- **Safe:** the environment, transactions and cursors close themselves, in any order.
- **Clear:** errors are values (`std::expected`), or exceptions with `lmdb::orThrow`.
- **Small:** one header, C++17 or C++23.
- **Tested:** more than 43 thousand comparisons with the C library.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(lmdb-cpp)
target_link_libraries(my_app PRIVATE lmdb_cpp::lmdb_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(lmdb_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE lmdb_cpp::lmdb_cpp)
```

The install puts `lmdb.h`, `liblmdb` and the two C++17 headers in `lmdb_cpp` subfolders, so it does not overwrite the files of a system LMDB.

</details>

### Step 2. Use it

```cpp
#include <lmdb.hpp>
#include <cstdio>

int main()
{
    std::filesystem::create_directories("example-db"); // the folder must exist

    lmdb::Options options;
    options.mapSize = 64 << 20; // the database can grow to 64 MiB at most
    auto env = lmdb::Env::open("example-db", options);
    if (!env) {
        std::fprintf(stderr, "open: %s\n", env.error().message.c_str());
        return 1;
    }
    const lmdb::Dbi db = lmdb::orThrow(env->mainDb()); // orThrow: an exception instead of checking

    auto write = lmdb::orThrow(env->beginWrite());
    lmdb::orThrow(write.put(db, "banana", "yellow"));
    lmdb::orThrow(write.put(db, "apple", "red"));
    lmdb::orThrow(write.commit()); // without commit() the destructor undoes the changes

    const auto read = lmdb::orThrow(env->beginRead());
    if (const auto value = lmdb::orThrow(read.get(db, "banana"))) // std::nullopt when there is no such key
        std::printf("banana: %.*s\n", int(value->size()), value->data());

    auto cursor = lmdb::orThrow(read.cursor(db));
    for (auto e = lmdb::orThrow(cursor.first()); e; e = lmdb::orThrow(cursor.next())) // in key order
        std::printf("%.*s\n", int(e->key.size()), e->key.data());
}
```

When the map has no more space, make it bigger and repeat the whole transaction:

```cpp
for (;;) {
    auto write = lmdb::orThrow(env.beginWrite());
    auto done = write.put(db, key, value);
    if (done)
        done = write.commit();
    if (done)
        break;
    if (done.error().code != lmdb::errc::map_full)
        throw std::system_error(done.error().code);
    write.abort(); // resize() does not work while any transaction is alive
    lmdb::orThrow(env.resize(env.mapSize() * 2));
}
```

## 📖 API

| Call | What it does |
|---|---|
| `lmdb::Env::open(path, options = {})` | Opens or creates a database in the existing folder `path` (`mdb_env_create`, `mdb_env_open`). |
| `lmdb::Options` | `mapSize` (the biggest size of the database in bytes; 0 is the size from the file, 1 MiB for a new database), `maxDbs` (how many named databases you can open), `maxReaders` (how many read transactions at one time in all processes, 126; the limit of the process that opened the database first counts, or a bigger one saved earlier in the lock file), `readOnly`, `noSubdir` (`path` is a file, not a folder), `sync`, `mode` (permissions of new files, not on Windows). |
| `lmdb::Sync` | What a system crash can do to committed transactions: `Full` nothing, `NoMeta` undoes the last one (`MDB_NOMETASYNC`), `None` undoes the last ones or damages the database (`MDB_NOSYNC`). |
| `Env::mainDb()` | The database without a name. |
| `Env::openDb(name)` | An existing named database; `notfound` when there is none. |
| `Env::createDb(name, keys = Keys::Unique)` | Opens a named database or creates it. `Keys::Duplicates`: one key can have many values (`MDB_DUPSORT`). |
| `Env::beginRead()` | `lmdb::ReadTxn`: a picture of the database from this moment, which does not change. |
| `Env::beginWrite()` | `lmdb::WriteTxn`: the only write transaction; it waits for its turn. |
| `Env::resize(bytes)`, `mapSize()` | Changes and returns the map size. `resize(0)` takes the size set by another process. |
| `Env::sync()` | Waits until everything is on the disk; needed only with `Sync::NoMeta` and `Sync::None`. |
| `Env::maxKeySize()` | The longest key in bytes (depends on the page size). |
| `ReadTxn::get(db, key)` | `std::optional<lmdb::View>`; the first value when the key has many. |
| `ReadTxn::cursor(db)` | `lmdb::Cursor` |
| `ReadTxn::abort()` | Ends the transaction; a `WriteTxn` ends without saving its changes. |
| `WriteTxn::put(db, key, value)` | Saves the value and replaces the old one; with `Keys::Duplicates` it adds the value next to the others. |
| `WriteTxn::insert(db, key, value)` | Saves only when the key does not exist (`MDB_NOOVERWRITE`); `false`: it existed, nothing changed. |
| `WriteTxn::del(db, key)` | Deletes the key with all its values; `false`: there was no such key. |
| `WriteTxn::del(db, key, value)` | Deletes one value of the key, only with `Keys::Duplicates`. |
| `WriteTxn::commit()` | Saves the changes and ends the transaction, also when it fails. |
| `Cursor::first()`, `last()`, `next()`, `prev()` | `std::optional<lmdb::Entry>` with `key` and `value`; `std::nullopt` at the end. |
| `Cursor::lowerBound(key)` | The first entry with a key not smaller than `key` (`MDB_SET_RANGE`). |
| `lmdb::View` | A `std::string_view` that also takes a `span`, `std::vector` and arrays of `std::uint8_t`; `bytes()` returns a `span`. |
| `lmdb::Result<T>` | `lmdb::expected<T, lmdb::Error>` |
| `lmdb::expected`, `lmdb::span` | `std::expected` and `std::span` when the standard library has them (C++23, C++20); in C++17 `tl::expected` and `nonstd::span` (span-lite) with almost the same interface. |
| `lmdb::orThrow(result)` | Returns the value or throws `std::system_error` with the same code. |

<details>
<summary><b>Good to know: how long data lives, threads, order of keys</b></summary>
<br>

- **How long a `View` lives.** A `View` from `get` or a cursor points inside the database. It is valid until the end of
  the transaction, and in a `WriteTxn` only until the next `put`, `insert` or `del`. Do not pass it directly to `put` or
  `insert` of the same transaction: C can move these bytes before it copies them and save wrong data without an error.
  Make a copy: `write.put(db, "b", std::string(*value))`. You can pass it to `del`.
- **Literals and `char` arrays.** A literal and a constant `char` array count as a whole, without one NUL at the end; a
  NUL inside is data. A `char*` pointer and a `char buf[N]` buffer do not compile, because it is not known how much data
  they hold. Use `std::string_view(p, n)`, or `std::string_view(p)` for text that ends with NUL (e.g. `argv[1]`).
  Be careful with a buffer seen through `const`, e.g. a field `char name[32]` in `const Record&`: for C++ it is a
  constant array, so all of it counts. Compare a result with `lmdb::View("a\0b")`: a plain `== "a\0b"` compares with a
  `std::string_view`, which reads only to the first NUL.
- **Writing: one at a time, in one thread.** End a `WriteTxn` in the thread that started it, because C ties the write
  lock to this thread. `commit()` in another thread is an error, but `abort()` and the destructor cannot report it, and
  the lock stays taken.
- **Reading: as many as you want.** You can give a `ReadTxn` to another thread (`MDB_NOTLS`), if only one thread uses it
  at a time. Keep it short: while it lives, the pages of its picture cannot be used again and the file grows.
- **`Dbi`** is a small value. It is valid as long as its `Env`, in transactions started after it was opened. Open all
  databases at the start of the program, outside a write transaction.
- You can move `Env`, `ReadTxn`, `WriteTxn` and `Cursor`, but you cannot copy them. You can destroy them in any order:
  the file closes after the last transaction, and a cursor returns `bad_txn` after the end of its transaction.
- You can write and delete while you go through the database: `next()` and `prev()` give the neighbors of the last
  returned entry in the current content of the database, also when this entry no longer exists. Each such write costs the
  cursor one search.
- Keys are compared byte by byte. Save numbers as big-endian with a fixed length, then the order is right.

</details>

## 🚨 Errors

`result.error()` is `lmdb::Error { std::error_code code; std::string message; }`. `MDB_*` codes have the category
`lmdb::category()` with the name `"lmdb"`. Compare them with `lmdb::errc`: `e.code == lmdb::errc::map_full`. System
errors have the category `std::generic_category()` (errno), or `std::system_category()` on Windows. Compare them with
`std::errc`: `e.code == std::errc::no_such_file_or_directory`. `message` is `code.message()` or a text that says what
was used in a wrong way. A missing key is not an error.

| Code | When |
|---|---|
| `errc::map_full` | the database reached `mapSize`: `abort()`, `resize()` and start again |
| `errc::bad_valsize` | an empty key, a key longer than `maxKeySize()`, a value of 4 GiB or more (on Windows more than 1 GiB minus 4 KiB); with `Keys::Duplicates` the key limits are also for values |
| `errc::bad_txn` | the transaction has ended, was moved, or an earlier error broke it (only `abort()` is left) |
| `errc::is_readonly` | `beginWrite()` or `createDb()` with `readOnly` |
| `errc::notfound` | `openDb()`: there is no such database |
| `errc::dbs_full` | more named databases than `maxDbs` |
| `errc::readers_full` | more read transactions at one time than `maxReaders` |
| `errc::incompatible` | `createDb()` with other `Keys` than the database has; a database with integer keys (`MDB_INTEGERKEY` and similar); the name is a normal key; `del(db, key, value)` without `Keys::Duplicates` |
| `errc::invalid`, `errc::version_mismatch` | this is not an LMDB file; a file with another format version, e.g. LMDB 0.9 |
| `errc::map_resized` | another process made the database bigger than `mapSize()`, or on Windows with `readOnly` made the file longer: `resize(0)` |
| `errc::panic` | the `Env` was closed after a failed `resize()`, or there was a serious write error; open the database again |
| `std::errc::resource_deadlock_would_occur` | this thread already has a write transaction (`beginWrite()`, opening databases) |
| `std::errc::device_or_resource_busy` | the database is already open in this process; `resize()` while a transaction is alive |
| `std::errc::operation_not_permitted` | `commit()` in another thread than `beginWrite()` |
| `std::errc::invalid_argument` | a `Dbi` from another `Env`, an `Env` after a move, a NUL character in the path or name, too big `maxDbs` |

The other `lmdb::errc` codes are the same `MDB_*` codes as in `lmdb.h`.

## 🔍 Differences from the C API

The wrapper returns the same results as the C API. The test does the same operations through raw C and through the
wrapper on two databases. In more than 43 thousand comparisons (more than 2 thousand are errors) it checks the codes and
all bytes. It uses empty and too long keys, a full map, too many databases and readers, foreign and cut files, a
read-only database and random sequences of operations. For cursors during writing, the test compares with a model on
`std::set`, because C itself makes mistakes there (point 16). A separate process makes the database bigger while it is
being read. The differences below are there on purpose. They are fixes:

<details>
<summary><b>Show all 19 differences</b></summary>
<br>

1. **A missing key is not an error.** `MDB_NOTFOUND`, and `MDB_KEYEXIST` from `insert`, are an empty `std::optional` or
   `false`.
2. **A second write transaction in the same thread.** On Linux, C blocks the thread forever. On Windows it lets both
   write to one shared transaction. The wrapper returns `resource_deadlock_would_occur`.
3. **The same database opened twice in one process.** C creates again the locks that are in use. The wrapper returns
   `device_or_resource_busy`.
4. **`resize()` while a transaction is alive.** In C the reader crashes. The wrapper returns `device_or_resource_busy`.
5. **A failed `resize()`.** C then has no map and crashes in the next transaction. The wrapper closes the `Env`,
   and later calls return `panic`.
6. **A cursor after the end of its transaction.** In LMDB 1.0.2 even `mdb_cursor_close` then reads freed memory, but
   `lmdb.h` allows this call. The wrapper closes the cursors before the end of the transaction and then returns
   `bad_txn`.
7. **Use after `commit()`, `abort()` or a move** is `bad_txn` (for `Env` `invalid_argument`), not a crash.
8. **A `Dbi` from another `Env`.** C takes the database that happens to have this number. The wrapper returns
   `invalid_argument`.
9. **Databases with `MDB_INTEGERKEY`, `MDB_INTEGERDUP` and `MDB_DUPFIXED`.** With a wrong key or value size, C reads past
   their end. The wrapper does not open such databases (`incompatible`).
10. **`createDb()` with other `Keys` than the database has.** C ignores the flag. The wrapper returns `incompatible`.
11. **`del(db, key, value)` without `Keys::Duplicates`.** C ignores the value and deletes the key. The wrapper returns
    `incompatible`.
12. **An empty path** in C opens `/data.mdb`; here it is `no_such_file_or_directory`. **A NUL in the path or name** cuts
    it in C; here it is `invalid_argument`.
13. **`maxDbs` over `INT_MAX / 128`.** In C the array size does not fit in an `int`. The wrapper returns
    `invalid_argument`.
14. **`commit()` in another thread.** C commits, but does not free the write lock. The wrapper returns
    `operation_not_permitted`, and the transaction stays open.
15. **The text of system errors** comes from `std::error_code`: on Windows `mdb_strerror` returns a pointer to a buffer
    that no longer exists.
16. **`next()` and `prev()` after a write in the same transaction.** With `Keys::Duplicates` or on the last entry, the C
    cursor can then repeat an entry, skip it or return an error. The wrapper finds its place again by key and value.
17. **`next()` after a `lowerBound()` that found nothing**, with `Keys::Duplicates`. C reads past the last entry of the
    page: it returns a deleted entry or a key that goes outside the page. The wrapper returns `std::nullopt`.
18. **A value over 1 GiB on Windows.** In C, `commit` can then write outside an array on the heap. The wrapper returns
    `bad_valsize`.
19. **`readOnly` on Windows, when another process makes the file longer.** C maps only as much of the file as there was
    when it was opened, and crashes on new pages. The wrapper returns `map_resized`, and after `resize(0)` it can read again.

</details>

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer and a compiler with C++17 or newer. CMake downloads LMDB with FetchContent (git, the
release tag from the first `GIT_TAG` in `CMakeLists.txt`). LMDB has no CMake files, so `CMakeLists.txt` builds
a static library `lmdb` from `mdb.c` and `midl.c`, without the tools and without `module.c`, which only loads
encryption plugins for these tools.
It also downloads two headers that replace missing types in C++17:
[tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and
[span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR:
  GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan
  (leaks, double free, access outside a buffer, undefined behavior). After the tests it installs the package
  and builds `test/consumer` with `find_package`, like another project would. UBSan does not check address alignment
  in LMDB itself: on x86 its code reads numbers from unaligned addresses on purpose.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if there is a newer LMDB release tag.
  If yes, it updates the first `GIT_TAG`, builds, runs the tests and opens an issue
  `Upstream <tag>: tests passed/failed` with the result and a ready change for `CMakeLists.txt` (one issue for each
  release). You can also start it by hand (Actions → Upstream → Run workflow).

</details>

## 🚧 Limits

- LMDB trusts the database file: a specially prepared file can crash the program. Do not open databases from a source
  you do not trust.
- The file format of LMDB 1.0 is different from 0.9. Move an old database with the tools `mdb_dump` (from 0.9) and
  `mdb_load` (from 1.0).
- Do not keep the database on a network disk or open it on two computers at the same time (a limit of LMDB).
- Not supported: nested transactions, your own compare functions, `MDB_RESERVE`, `MDB_APPEND`, `MDB_WRITEMAP`,
  cursor operations on duplicates (counting, jump to the next key) and writing through a cursor, deleting a whole
  database (`mdb_drop`), statistics, the list of readers, a copy of a live database, incremental copies, encryption
  and checksums.
- `std::string` and `std::vector` inside the wrapper can throw `std::bad_alloc` when there is not enough memory.

## 📄 License

LMDB uses the OpenLDAP Public License 2.8 (file `LICENSE` in the LMDB source) and is linked statically here.
The wrapper itself uses the MIT license (file `LICENSE`). The two C++17 headers installed with the package have their own
licenses: tl::expected CC0, span-lite Boost Software License 1.0.

---

🤖 AI model used: Claude Opus 5.6 eXtra
