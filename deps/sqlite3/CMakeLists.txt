cmake_minimum_required(VERSION 3.10)

project(sqlite3 LANGUAGES C)

# tjs-sqlite3.c is sqlite3.c with one helper that reads its private structures.
add_library(sqlite3 STATIC
    tjs-sqlite3.c
)
set_target_properties(sqlite3 PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
)
if(CMAKE_C_COMPILER_ID MATCHES "GNU")
    target_compile_options(sqlite3 PRIVATE -Wno-stringop-overread -Wno-discarded-qualifiers)
endif()
target_compile_definitions(sqlite3 PRIVATE
    HAVE_INT16_T=1
    HAVE_INT32_T=1
    HAVE_INT8_T=1
    HAVE_STDINT_H=1
    HAVE_UINT16_T=1
    HAVE_UINT32_T=1
    HAVE_UINT8_T=1
    HAVE_USLEEP=1
    SQLITE_DEFAULT_CACHE_SIZE=-16384
    SQLITE_DEFAULT_FOREIGN_KEYS=1
    SQLITE_DEFAULT_MEMSTATUS=0
    SQLITE_DEFAULT_PAGE_SIZE=8192
    SQLITE_DEFAULT_WAL_SYNCHRONOUS=1
    SQLITE_ENABLE_FTS5
    SQLITE_ENABLE_MATH_FUNCTIONS
    SQLITE_ENABLE_RTREE
    SQLITE_ENABLE_UPDATE_DELETE_LIMIT
    SQLITE_LIKE_DOESNT_MATCH_BLOBS
    SQLITE_OMIT_DECLTYPE
    SQLITE_OMIT_DEPRECATED
    SQLITE_OMIT_GET_TABLE
    SQLITE_OMIT_SHARED_CACHE
    SQLITE_OMIT_TCL_VARIABLE
    SQLITE_STRICT_SUBTYPE=1
    SQLITE_THREADSAFE=2
    SQLITE_TRACE_SIZE_LIMIT=32
    SQLITE_USE_URI=0
)
if (CMAKE_BUILD_TYPE MATCHES Debug)
    target_compile_definitions(sqlite3 PRIVATE
        SQLITE_DEBUG
        SQLITE_MEMDEBUG
        SQLITE_ENABLE_API_ARMOR
        SQLITE_WIN32_MALLOC_VALIDATE
    )
endif()

if(BUILD_WITH_SQLITE_PGO)
    if(NOT CMAKE_C_COMPILER_ID STREQUAL "AppleClang" OR NOT TJS_ZIG_TARGET MATCHES "^aarch64-macos")
        message(FATAL_ERROR "BUILD_WITH_SQLITE_PGO: the profile is recorded for aarch64-macos with Apple clang")
    endif()
    # Kept as text, and made binary by the llvm-profdata of the compiler that
    # reads it: the binary format changes between compiler versions.
    set(TJS_SQLITE_PROFILE "${CMAKE_CURRENT_BINARY_DIR}/tjs-sqlite3.profdata")
    add_custom_command(
        OUTPUT "${TJS_SQLITE_PROFILE}"
        COMMAND xcrun llvm-profdata merge -o "${TJS_SQLITE_PROFILE}" "${CMAKE_CURRENT_SOURCE_DIR}/tjs-sqlite3.proftext"
        DEPENDS tjs-sqlite3.proftext
        VERBATIM
    )
    target_sources(sqlite3 PRIVATE "${TJS_SQLITE_PROFILE}")
    set_source_files_properties(tjs-sqlite3.c PROPERTIES OBJECT_DEPENDS "${TJS_SQLITE_PROFILE}")
    # clang only warns when it ignores counts: of a function whose shape has
    # changed since the recording, or of the whole file when it reads the profile
    # by another version's rules. Errors, so that a SQLite or compiler update
    # records it again.
    target_compile_options(sqlite3 PRIVATE
        "-fprofile-instr-use=${TJS_SQLITE_PROFILE}"
        -Werror=profile-instr-out-of-date
        -Werror=profile-instr-unprofiled
    )
endif()

target_include_directories(sqlite3 PUBLIC .)
