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
