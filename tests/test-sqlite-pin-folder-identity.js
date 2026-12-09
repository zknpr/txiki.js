import assert from 'tjs:assert';
import path from 'tjs:path';
import { Database, pinFolder, pinFolderByIdentity } from 'tjs:sqlite';


if (navigator.userAgentData.platform !== 'macOS') {
    /* Holding a folder by its identity name is macOS only. */
    assert.throws(() => pinFolderByIdentity('/tmp', '/.vol/1/2'), Error);
    tjs.exit(0);
}

// A database opened at a name inside a folder held by its identity name keeps
// that name (PRAGMA database_list, and the journal names SQLite derives from
// it), and SQLite opens it and its journals through /.vol/<dev>/<ino>: with the
// folder renamed, and then a link to another folder put at its path, reads stay
// in the held folder and a write transaction's journal, a WAL database's -wal
// and -shm are made there. The control is a connection opened by path in
// another process, which reaches the other folder. Its locks and WAL index are
// the ones a connection by path takes.

// SQLite flushes the folder of a journal it has just made by opening the folder
// by name. The recorder (tests/fixtures/sqlite-test-ext.c) sits under that flush,
// put in place before the hold, so it is handed the name each flush opens: the
// journal's name, which stays the one SQLite derives from the database's, so the
// flush opens the folder by its path and never by its identity name.
const extension = './build/libsqlite-test.dylib';
const recorder = new Database();

recorder.loadExtension(extension, 'sqlite_test_record_folder_flushes_init');

const flushes = () => recorder.prepare('SELECT folder_flushes() AS f').all()[0].f.split('\n').filter(Boolean);

// TJS_PIN_FOLDER_ROOT puts the folders on another volume.
const base = tjs.env.TJS_PIN_FOLDER_ROOT ?? tjs.tmpDir;
const root = await tjs.realPath(await tjs.makeTempDir(path.join(base, 'tjs-pin-identity-XXXXXX')));
const folder = path.join(root, 'picked');
const away = path.join(root, 'picked.away');
const other = path.join(root, 'other');
await tjs.makeDir(folder);
await tjs.makeDir(other);

const exists = async (target) => {
    try {
        await tjs.lstat(target);

        return true;
    } catch (e) {
        assert.eq(e.code, 'ENOENT');

        return false;
    }
};
const rows = (db) => db.prepare('SELECT group_concat(v, \'|\') AS v FROM t').all()[0].v;
const identityName = async (target) => {
    const st = await tjs.stat(target);

    return `/.vol/${st.dev}/${st.ino}`;
};

// Runs a module body in another process, which pins nothing, and returns what
// it printed.
const elsewhere = async (body) => {
    const child = tjs.spawn([ tjs.exePath, 'eval', `import('tjs:sqlite').then(({ Database }) => {${body}})` ], { stdout: 'pipe' });
    const reader = child.stdout.getReader();
    const decoder = new TextDecoder();
    let seen = '';

    for (;;) {
        const { value, done } = await reader.read();

        if (done) {
            break;
        }

        seen += decoder.decode(value, { stream: true });
    }

    await child.wait();

    return seen.trim();
};
const byPath = JSON.stringify(path.join(folder, 'x.db'));

let seed = new Database(path.join(folder, 'x.db'));

seed.exec("CREATE TABLE t (v TEXT); INSERT INTO t VALUES ('PICKED')");
seed.close();
seed = new Database(path.join(other, 'x.db'));
seed.exec("CREATE TABLE t (v TEXT); INSERT INTO t VALUES ('OTHER')");
seed.close();

const held = await identityName(folder);

assert.throws(() => pinFolderByIdentity('relative', held), TypeError);
assert.throws(() => pinFolderByIdentity(folder, 3), TypeError);
for (const malformed of [ '/.vol/1', '/.vol/a/2', '/.vol/1/2/3', '/.vol/1/2/', '/tmp', held + '/..' ]) {
    assert.throws(() => pinFolderByIdentity(folder, malformed), Error, `${malformed} is not an identity name`);
}
const otherName = await identityName(other);

// The call does not look the folder up (the caller has): a well-formed name is
// held as given.
assert.eq(pinFolderByIdentity(folder, held), true, 'the folder is held');
assert.eq(pinFolderByIdentity(folder + '/', held), true, 'the same folder again');
assert.throws(() => pinFolderByIdentity(other, otherName), Error, 'one folder per process');
assert.throws(() => pinFolderByIdentity(folder, otherName), Error, 'the folder by another name');
const handle = await tjs.open(other, 'r');

assert.throws(() => pinFolder(folder, handle.fileno()), Error, 'not pinned by a descriptor as well');
await handle.close();

const db = new Database(path.join(folder, 'x.db'), {});
const named = () => db.prepare('PRAGMA database_list').all().find(row => row.name === 'main').file;

assert.eq(named(), path.join(folder, 'x.db'), 'the name is kept as given');
assert.eq(rows(db), 'PICKED');

// A write transaction's journal is made beside the database, and its folder is
// flushed by the folder's path.
flushes();
db.exec("BEGIN IMMEDIATE; INSERT INTO t VALUES ('J1'); COMMIT");
assert.eq(flushes().join(','), path.join(folder, 'x.db-journal'), 'the flush opens the folder of the journal by its path');
db.exec("DELETE FROM t WHERE v = 'J1'");
flushes();

// Its locks and a by-path connection's exclude each other, in both orders.
db.exec('BEGIN IMMEDIATE');
assert.eq(
    await elsewhere(`
        const db = new Database(${byPath}, {});
        try { db.exec('BEGIN IMMEDIATE'); console.log('began'); } catch (e) { console.log(e.errno); }
        db.close();`),
    '5',
    'a connection by path finds the database locked (SQLITE_BUSY)',
);
db.exec('COMMIT');
assert.eq(
    await elsewhere(`
        const db = new Database(${byPath}, {});
        db.exec('BEGIN IMMEDIATE'); console.log('began'); db.exec('COMMIT');
        db.close();`),
    'began',
    'control: and unlocked after the commit',
);

// WAL: the -wal and -shm are the ones a connection by path uses.
db.exec('PRAGMA journal_mode = WAL');
db.exec("INSERT INTO t VALUES ('W1')");
assert.eq(
    await elsewhere(`
        const db = new Database(${byPath}, {});
        console.log(db.prepare("SELECT group_concat(v, '|') AS v FROM t").all()[0].v);
        db.exec("INSERT INTO t VALUES ('E1')");
        db.close();`),
    'PICKED|W1',
    'a connection by path reads what the held one wrote',
);
assert.eq(rows(db), 'PICKED|W1|E1', 'and the held one reads what it wrote');
db.exec('BEGIN IMMEDIATE');
assert.eq(
    await elsewhere(`
        const db = new Database(${byPath}, {});
        try { db.exec('BEGIN IMMEDIATE'); console.log('began'); } catch (e) { console.log(e.errno); }
        db.close();`),
    '5',
    'in WAL too, a connection by path finds the write lock taken',
);
db.exec('COMMIT');
db.exec('PRAGMA journal_mode = DELETE');
assert.ok(!(await exists(path.join(folder, 'x.db-wal'))), 'the -wal is gone with DELETE mode');

// The folder renamed, nothing at its path: the database and its journal are
// still reached, in the folder where it now is.
await tjs.rename(folder, away);
assert.eq(rows(db), 'PICKED|W1|E1', 'a read after the rename');
flushes();
db.exec('BEGIN IMMEDIATE');
db.exec("INSERT INTO t VALUES ('RENAMED')");
assert.ok(await exists(path.join(away, 'x.db-journal')), 'the journal is made in the renamed folder');
db.exec('COMMIT');
assert.eq(flushes().join(','), path.join(folder, 'x.db-journal'), 'its flush still names the folder by its path, which leads nowhere now');
assert.ok(!(await exists(path.join(away, 'x.db-journal'))), 'and removed from it');
assert.eq(named(), path.join(folder, 'x.db'), 'the name is still the one given');

// Then a link to another folder put at its path.
await tjs.symlink(other, folder);
assert.eq(
    await elsewhere(`
        const db = new Database(${byPath}, { readOnly: true });
        console.log(db.prepare('SELECT group_concat(v) AS v FROM t').all()[0].v);
        db.close();`),
    'OTHER',
    'control: a connection by path in another process opens the other folder',
);
assert.eq(rows(db), 'PICKED|W1|E1|RENAMED', 'a read stays in the held folder');
db.exec('BEGIN IMMEDIATE');
db.exec("INSERT INTO t VALUES ('LINKED')");
assert.ok(await exists(path.join(away, 'x.db-journal')), 'the journal is made in the held folder');
assert.ok(!(await exists(path.join(other, 'x.db-journal'))), 'and not in the other');
db.exec('COMMIT');
db.exec('PRAGMA journal_mode = WAL');
db.exec("INSERT INTO t VALUES ('WAL')");
assert.ok(await exists(path.join(away, 'x.db-wal')) && await exists(path.join(away, 'x.db-shm')), 'the -wal and -shm are in the held folder');
assert.ok(!(await exists(path.join(other, 'x.db-wal'))) && !(await exists(path.join(other, 'x.db-shm'))), 'and not in the other');
db.exec('PRAGMA journal_mode = DELETE');
await tjs.remove(folder);
await tjs.rename(away, folder);
assert.eq(rows(db), 'PICKED|W1|E1|RENAMED|LINKED|WAL');
db.close();
assert.ok(flushes().every(name => !name.startsWith('/.vol/')), 'no flush names the folder by its identity');

const after = new Database(path.join(other, 'x.db'), { readOnly: true });

assert.eq(rows(after), 'OTHER', 'the other database is as it was');
after.close();

// A name outside the held folder, or below it, is opened by its path, and
// SQLite names it as it always does.
const outside = new Database(path.join(other, 'z.db'));

outside.exec('CREATE TABLE u (v); INSERT INTO u VALUES (1)');
assert.eq(outside.prepare('PRAGMA database_list').all()[0].file, path.join(other, 'z.db'));
outside.close();

// A link at a name inside the held folder is not followed: SQLite keeps that name
// as given and opens every file O_NOFOLLOW, so the open fails (SQLITE_CANTOPEN).
// The control is the same link outside the held folder, which SQLite resolves.
await tjs.symlink(path.join(other, 'x.db'), path.join(folder, 'linked.db'));
let linkErrno = null;

try {
    new Database(path.join(folder, 'linked.db'), { readOnly: true });
} catch (e) {
    linkErrno = e.errno;
}

assert.eq(linkErrno, 14, 'a link inside the held folder is not followed');
await tjs.symlink(path.join(other, 'x.db'), path.join(other, 'linked.db'));
const viaLink = new Database(path.join(other, 'linked.db'), { readOnly: true });

assert.eq(rows(viaLink), 'OTHER', 'control: outside the held folder SQLite resolves the link');
viaLink.close();

await tjs.makeDir(path.join(folder, 'below'));
const below = new Database(path.join(folder, 'below', 'y.db'));

below.exec('CREATE TABLE u (v)');
assert.eq(below.prepare('PRAGMA database_list').all()[0].file, path.join(folder, 'below', 'y.db'));
below.close();

recorder.close();
await tjs.remove(root, { recursive: true });
