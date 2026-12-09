/*
 * The SQLite amalgamation, compiled as one translation unit with the helper
 * below, which needs its private definitions. The build compiles this file
 * in place of sqlite3.c (CMakeLists.txt), so the helper reads SQLite's own
 * structures with the compiler checking each field it names.
 */
#include "sqlite3.c"

int tjs_sqlite3_main_file_descriptor(sqlite3 *db);

/* The descriptor the main database of db is open on when a unix VFS opened
   it, and -1 for anything else: no main file (":memory:", a temporary
   database), a file of another VFS, another system. Every file a unix VFS
   opens, the pinned folder's included (it opens files with the unix VFS's own
   xOpen), is a unixFile, whose methods all read with unixRead. */
int tjs_sqlite3_main_file_descriptor(sqlite3 *db) {
#if SQLITE_OS_UNIX
    sqlite3_file *file = 0;
    if (sqlite3_file_control(db, "main", SQLITE_FCNTL_FILE_POINTER, &file) != SQLITE_OK || file == 0 ||
        file->pMethods == 0 || file->pMethods->xRead != unixRead) {
        return -1;
    }
    return ((unixFile *) file)->h;
#else
    (void) db;
    return -1;
#endif
}

sqlite3_vfs *tjs_sqlite3_set_connection_vfs(sqlite3 *db, sqlite3_vfs *vfs);

/* Sets the VFS the connection opens a new file with (an ATTACH, so VACUUM
   INTO's target among them, and a temporary file) and returns the one it had.
   The files it has open keep theirs. The caller has the connection to itself
   from this call to the one that puts the previous VFS back. */
sqlite3_vfs *tjs_sqlite3_set_connection_vfs(sqlite3 *db, sqlite3_vfs *vfs) {
    sqlite3_vfs *previous = db->pVfs;
    db->pVfs = vfs;
    return previous;
}
