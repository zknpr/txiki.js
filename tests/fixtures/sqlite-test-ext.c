#include <sqlite3ext.h>

SQLITE_EXTENSION_INIT1

void fn(sqlite3_context* context ,int argc, sqlite3_value** argv) {
  sqlite3_result_int64(context, 43);
}

#ifdef _WIN32
__declspec(dllexport)
#endif

int sqlite_test_ext_init(
  sqlite3 *db,
  char **pzErrMsg,
  const sqlite3_api_routines *pApi
){
  int rc = SQLITE_OK;
  SQLITE_EXTENSION_INIT2(pApi);
  /* Insert here calls to
  **     sqlite3_create_function_v2(),
  **     sqlite3_create_collation_v2(),
  **     sqlite3_create_module_v2(), and/or
  **     sqlite3_vfs_register()
  ** to register the new features that your extension adds.
  */
  sqlite3_create_function_v2(db,"testfn",0, SQLITE_UTF8|SQLITE_INNOCUOUS|SQLITE_DETERMINISTIC, 0, fn, 0, 0, 0);
  return rc;
}

#ifndef _WIN32
#include <string.h>

/* A recorder under SQLite's folder flush (the "openDirectory" system call):
   folder_flushes() answers the names the flushes since its last call were
   handed, one a line. Installed once, under whatever call is in place, so a
   map put in front of it later (tjs:sqlite mapFolderFlush) hands it the name
   it opens. */
static sqlite3_syscall_ptr record_next_open_directory;
static char recorded_flushes[16384];

static int record_open_directory(const char *path, int *fd) {
  size_t used = strlen(recorded_flushes);
  size_t len = strlen(path);
  if (used + len + 2 < sizeof recorded_flushes) {
    memcpy(recorded_flushes + used, path, len);
    recorded_flushes[used + len] = '\n';
    recorded_flushes[used + len + 1] = '\0';
  }
  return ((int (*)(const char *, int *)) record_next_open_directory)(path, fd);
}

static void folder_flushes(sqlite3_context *context, int argc, sqlite3_value **argv) {
  sqlite3_result_text(context, recorded_flushes, -1, SQLITE_TRANSIENT);
  recorded_flushes[0] = '\0';
}

int sqlite_test_record_folder_flushes_init(
  sqlite3 *db,
  char **pzErrMsg,
  const sqlite3_api_routines *pApi
){
  SQLITE_EXTENSION_INIT2(pApi);
  if (!record_next_open_directory) {
    sqlite3_vfs *vfs = sqlite3_vfs_find("unix");
    if (!vfs || vfs->iVersion < 3) return SQLITE_ERROR;
    sqlite3_syscall_ptr next = vfs->xGetSystemCall(vfs, "openDirectory");
    if (!next) return SQLITE_ERROR;
    record_next_open_directory = next;
    if (vfs->xSetSystemCall(vfs, "openDirectory", (sqlite3_syscall_ptr) record_open_directory) != SQLITE_OK) {
      record_next_open_directory = 0;
      return SQLITE_ERROR;
    }
  }
  return sqlite3_create_function_v2(db, "folder_flushes", 0, SQLITE_UTF8, 0, folder_flushes, 0, 0, 0);
}

/* fail_next_system_call(name): the next replacement of the unix VFS's system
   call `name` (xSetSystemCall) is refused with SQLITE_ERROR and changes
   nothing; every other replacement goes through, as do the ones after it. */
static int (*real_set_system_call)(sqlite3_vfs *, const char *, sqlite3_syscall_ptr);
static char refused_system_call[32];

static int refusing_set_system_call(sqlite3_vfs *vfs, const char *name, sqlite3_syscall_ptr call) {
  if (name && refused_system_call[0] && strcmp(name, refused_system_call) == 0) {
    refused_system_call[0] = '\0';
    return SQLITE_ERROR;
  }
  return real_set_system_call(vfs, name, call);
}

static void fail_next_system_call(sqlite3_context *context, int argc, sqlite3_value **argv) {
  const char *name = (const char *) sqlite3_value_text(argv[0]);
  if (!name || strlen(name) >= sizeof refused_system_call) {
    sqlite3_result_error(context, "fail_next_system_call takes a system call's name", -1);
    return;
  }
  strcpy(refused_system_call, name);
}

int sqlite_test_fail_system_call_init(
  sqlite3 *db,
  char **pzErrMsg,
  const sqlite3_api_routines *pApi
){
  SQLITE_EXTENSION_INIT2(pApi);
  if (!real_set_system_call) {
    sqlite3_vfs *vfs = sqlite3_vfs_find("unix");
    if (!vfs || vfs->iVersion < 3 || !vfs->xSetSystemCall) return SQLITE_ERROR;
    real_set_system_call = vfs->xSetSystemCall;
    vfs->xSetSystemCall = refusing_set_system_call;
  }
  return sqlite3_create_function_v2(db, "fail_next_system_call", 1, SQLITE_UTF8, 0, fail_next_system_call, 0, 0, 0);
}
#endif
