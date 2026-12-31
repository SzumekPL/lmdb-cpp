#ifdef _WIN32
#include <windows.h> // without NOMINMAX on purpose: its min/max macros must not break lmdb.hpp
#endif
#include <lmdb.hpp>

int main()
{
    namespace fs = std::filesystem;
    const fs::path dir = "lmdb_cpp_consumer"; // in the build folder: two builds may run at once
    fs::remove_all(dir); // left by a failed run
    fs::create_directory(dir);
    bool ok = false;
    {
        auto env = lmdb::orThrow(lmdb::Env::open(dir));
        const lmdb::Dbi db = lmdb::orThrow(env.mainDb());
        auto w = lmdb::orThrow(env.beginWrite());
        lmdb::orThrow(w.put(db, "key", "value"));
        lmdb::orThrow(w.commit());
        const auto r = lmdb::orThrow(env.beginRead());
        ok = lmdb::orThrow(r.get(db, "key")) == lmdb::View("value");
    }
    fs::remove_all(dir);
    return ok ? 0 : 1;
}
