import assert from 'tjs:assert';
import { AsyncDatabase, Database } from 'tjs:sqlite';


const SQLITE_ERROR = 1;
const SQLITE_AUTH = 23;

// The pragmas that make the engine touch a path the SQL chose. The runtime's
// authorizer refuses each of them, in every spelling, before SQLite acts.
const PATH_PRAGMAS = [ 'temp_store_directory', 'data_store_directory', 'lock_proxy_file' ];

// PRAGMA pragma_list on SQLite 3.55.0 with this repository's build flags, each
// entry reviewed for what it touches. Only the three PATH_PRAGMAS take a path
// or a filename; every other entry takes nothing, a number, a keyword or the
// name of a schema object. A SQLite update that adds or removes a pragma fails
// here until the change has been reviewed and this list updated.
const REVIEWED_PRAGMAS = [
    'analysis_limit',
    'application_id',
    'auto_vacuum',
    'automatic_index',
    'busy_timeout',
    'cache_size',
    'cache_spill',
    'case_sensitive_like',
    'cell_size_check',
    'checkpoint_fullfsync',
    'collation_list',
    'compile_options',
    'count_changes',
    'data_version',
    'database_list',
    'defer_foreign_keys',
    'empty_result_callbacks',
    'encoding',
    'foreign_key_check',
    'foreign_key_list',
    'foreign_keys',
    'freelist_count',
    'full_column_names',
    'fullfsync',
    'function_list',
    'hard_heap_limit',
    'ignore_check_constraints',
    'incremental_vacuum',
    'index_info',
    'index_list',
    'index_xinfo',
    'integrity_check',
    'journal_mode',
    'journal_size_limit',
    'legacy_alter_table',
    'locking_mode',
    'max_page_count',
    'mmap_size',
    'module_list',
    'optimize',
    'page_count',
    'page_size',
    'pragma_list',
    'query_only',
    'quick_check',
    'read_uncommitted',
    'recursive_triggers',
    'reverse_unordered_selects',
    'schema_version',
    'secure_delete',
    'short_column_names',
    'shrink_memory',
    'soft_heap_limit',
    'synchronous',
    'table_info',
    'table_list',
    'table_xinfo',
    'temp_store',
    'temp_store_directory', // takes a directory
    'threads',
    'trusted_schema',
    'user_version',
    'wal_autocheckpoint',
    'wal_checkpoint',
    'writable_schema',
];

// A Debug build compiles SQLite with SQLITE_DEBUG (deps/sqlite3/CMakeLists.txt),
// which adds these. They switch tracing on and report lock and schema state;
// none takes a path.
const DEBUG_PRAGMAS = [
    'lock_status',
    'parser_trace',
    'sql_trace',
    'stats',
    'vdbe_addoptrace',
    'vdbe_debug',
    'vdbe_eqp',
    'vdbe_listing',
    'vdbe_trace',
];

// SQLite compiles these only on one platform: data_store_directory under
// _WIN32, lock_proxy_file where SQLITE_ENABLE_LOCKING_STYLE defaults to 1,
// which is Apple's.
const PLATFORM_PRAGMAS = {
    macOS: [ 'lock_proxy_file' ], // takes a filename
    Windows: [ 'data_store_directory' ], // takes a directory
};

const quote = text => `'${text.replaceAll('\'', '\'\'')}'`;

function caught(operation) {
    try {
        operation();
    } catch (error) {
        return error;
    }
}

async function caughtAsync(promise) {
    try {
        await promise;
    } catch (error) {
        return error;
    }
}

function assertNotAuthorized(error, message) {
    assert.ok(error, message);
    assert.eq(error.errno, SQLITE_AUTH, `${message} (SQLITE_AUTH, got ${error.errno}: ${error.message})`);
    assert.eq(error.message, 'not authorized', `${message} (SQLite's message)`);
}

async function exists(path) {
    try {
        await tjs.stat(path);

        return true;
    } catch {
        return false;
    }
}

async function entries(path) {
    const names = [];

    for await (const entry of await tjs.readDir(path)) {
        names.push(entry.name);
    }

    return names.sort();
}

// Every way SQLite's grammar lets a statement name the pragma: any case, a
// schema prefix, each quoting style, comments between tokens, an EXPLAIN
// prefix, a statement later in a script, the read form, both assignment forms
// and each kind of value.
function spellingsOf(name, value) {
    const upper = name.toUpperCase();
    const mixed = [ ...name ].map((c, i) => (i % 2 ? c.toUpperCase() : c)).join('');
    const v = quote(value);

    return [
        `PRAGMA ${name}`,
        `PRAGMA ${name} = ${v}`,
        `PRAGMA ${name}(${v})`,
        `PRAGMA ${name} = ''`,
        `PRAGMA ${name} = -1`,
        `PRAGMA ${name} = 1`,
        `PRAGMA ${name} = ${name}`,
        `pragma ${upper} = ${v}`,
        `PrAgMa ${mixed}`,
        `PRAGMA main.${name} = ${v}`,
        `PRAGMA temp.${name}`,
        `PRAGMA "main"."${name}" = ${v}`,
        `PRAGMA "${name}" = ${v}`,
        `PRAGMA [${name}] = ${v}`,
        `PRAGMA \`${name}\` = ${v}`,
        `PRAGMA '${name}' = ${v}`,
        `PRAGMA [${upper}]`,
        `/* a */ PRAGMA /* b */ main /* c */ . /* d */ ${name} /* e */ = /* f */ ${v} /* g */`,
        `-- a\nPRAGMA\n-- b\n${name}\n-- c\n=\n${v}`,
        `EXPLAIN PRAGMA ${name} = ${v}`,
        `EXPLAIN QUERY PLAN PRAGMA ${name} = ${v}`,
        `explain query plan pragma main.[${name}]`,
        `  \t\n PRAGMA ${name} = ${v};`,
    ];
}

function scriptsOf(name, value) {
    return [
        `SELECT 1; PRAGMA ${name} = ${quote(value)}`,
        `PRAGMA user_version; PRAGMA main."${name}"`,
    ];
}

function pragmaListIsReviewed() {
    const db = new Database();
    const listed = db.prepare('PRAGMA pragma_list').all().map(row => row.name);
    const debug = db.prepare('PRAGMA compile_options').all().some(row => row.compile_options === 'DEBUG');
    const { platform } = navigator.userAgentData;
    const expected = [
        ...REVIEWED_PRAGMAS,
        ...(PLATFORM_PRAGMAS[platform] ?? []),
        ...(debug ? DEBUG_PRAGMAS : []),
    ].sort();

    db.close();

    const added = listed.filter(name => !expected.includes(name));
    const removed = expected.filter(name => !listed.includes(name));

    assert.ok(
        added.length === 0 && removed.length === 0,
        `pragma_list on ${platform}${debug ? ' (debug)' : ''} differs from the reviewed list: ` +
            `added ${JSON.stringify(added)}, removed ${JSON.stringify(removed)}`,
    );
}

async function pathPragmasAreRefused(dir) {
    const dbPath = `${dir}/main.db`;
    const missing = `${dir}/missing-directory`;
    const lockTarget = `${dir}/outside/missing/lockfile`;
    const db = new Database(dbPath, { create: true });

    db.exec('CREATE TABLE t(v); INSERT INTO t VALUES (1);');

    for (const name of PATH_PRAGMAS) {
        // A directory that exists, one that does not (without the refusal
        // temp_store_directory answers "not a writable directory" for it, from
        // the access call), and a lock file in directories that do not exist.
        for (const value of [ dir, missing, lockTarget ]) {
            for (const sql of spellingsOf(name, value)) {
                assertNotAuthorized(caught(() => db.prepare(sql)), `prepare refuses ${JSON.stringify(sql)}`);
                assertNotAuthorized(caught(() => db.exec(sql)), `exec refuses ${JSON.stringify(sql)}`);
            }

            for (const sql of scriptsOf(name, value)) {
                assertNotAuthorized(caught(() => db.exec(sql)), `exec refuses the script ${JSON.stringify(sql)}`);
            }
        }

        // The table-valued form does not exist for these pragmas: SQLite
        // registers it only for pragmas that return rows.
        const tableValued = caught(() => db.prepare(`SELECT * FROM pragma_${name}`));

        assert.ok(tableValued, `pragma_${name} does not compile`);
        assert.eq(tableValued.errno, SQLITE_ERROR, `pragma_${name} is not a table (errno)`);
        assert.eq(tableValued.message, `no such table: pragma_${name}`, `pragma_${name} is not a table`);
    }

    assert.eq(db.prepare('SELECT v FROM t').all()[0].v, 1, 'the connection still reads after the refusals');
    db.close();

    // lock_proxy_file, accepted, creates a conch file beside the database at
    // compile time and the lock file, with its directories, at the next lock.
    assert.ok(!(await exists(`${dir}/outside`)), 'no refused pragma created the lock file or its directories');
    assert.eq(
        JSON.stringify(await entries(dir)),
        JSON.stringify([ 'main.db' ]),
        'no refused pragma created a file beside the database',
    );

    const readOnly = new Database(dbPath, { readOnly: true });

    for (const name of PATH_PRAGMAS) {
        assertNotAuthorized(
            caught(() => readOnly.prepare(`PRAGMA ${name}`)),
            `a read-only connection refuses PRAGMA ${name}`,
        );
        assertNotAuthorized(
            caught(() => readOnly.exec(`PRAGMA ${name} = ${quote(dir)}`)),
            `a read-only connection refuses setting ${name}`,
        );
    }

    readOnly.close();

    const asyncDb = new AsyncDatabase(dbPath);

    for (const name of PATH_PRAGMAS) {
        assertNotAuthorized(
            await caughtAsync(asyncDb.all(`PRAGMA ${name}`, [])),
            `the thread pool refuses PRAGMA ${name}`,
        );
        assertNotAuthorized(
            await caughtAsync(asyncDb.run(`PRAGMA main.${name} = ${quote(dir)}`, [])),
            `the thread pool refuses setting ${name}`,
        );
    }

    await asyncDb.close();
}

async function otherPragmasStillRun(dir) {
    const db = new Database(`${dir}/other.db`, { create: true });

    db.exec('CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);');
    db.exec('PRAGMA user_version = 7');
    assert.eq(db.prepare('PRAGMA user_version').all()[0].user_version, 7, 'user_version still runs');
    assert.eq(db.prepare('PRAGMA main.journal_mode').all()[0].journal_mode, 'delete', 'journal_mode still runs');
    assert.eq(
        JSON.stringify(db.prepare('PRAGMA table_info(t)').all().map(row => row.name)),
        JSON.stringify([ 'a', 'b' ]),
        'table_info still runs',
    );
    assert.eq(
        db.prepare('SELECT count(*) AS n FROM pragma_table_info(\'t\')').all()[0].n,
        2,
        'pragma_table_info still runs',
    );
    // temp_store is a prefix of temp_store_directory; a longer name is an
    // unknown pragma, which SQLite ignores.
    db.exec('PRAGMA temp_store = MEMORY');
    assert.eq(db.prepare('PRAGMA temp_store').all()[0].temp_store, 2, 'temp_store still runs');
    db.exec('PRAGMA temp_store_directoryx = 1');
    assert.ok(db.prepare('EXPLAIN PRAGMA user_version').all().length > 0, 'EXPLAIN of an ordinary pragma still runs');
    db.close();

    const asyncDb = new AsyncDatabase(`${dir}/other.db`);

    assert.eq(
        (await asyncDb.all('PRAGMA user_version', []))[0].user_version,
        7,
        'the thread pool still runs user_version',
    );
    await asyncDb.close();
}

function attachIsStillRefused(dir) {
    const db = new Database(`${dir}/attach.db`, { create: true });
    const error = caught(() => db.exec(`ATTACH ${quote(`${dir}/other.db`)} AS x`));

    assert.ok(error, 'ATTACH is still refused');
    assert.eq(error.errno, SQLITE_AUTH, 'ATTACH is still refused (SQLITE_AUTH)');
    db.close();
}

const root = await tjs.makeTempDir(`${tjs.tmpDir}/tjs-sqlite-path-pragmas-XXXXXX`);

try {
    const refusals = `${root}/refusals`;
    const others = `${root}/others`;

    await tjs.makeDir(refusals);
    await tjs.makeDir(others);
    pragmaListIsReviewed();
    await pathPragmasAreRefused(refusals);
    await otherPragmasStillRun(others);
    attachIsStillRefused(others);
} finally {
    await tjs.remove(root, { recursive: true });
}

console.log('sqlite path pragmas: passed');
