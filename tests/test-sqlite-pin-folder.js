import assert from 'tjs:assert';
import path from 'tjs:path';
import { Database, pinFolder } from 'tjs:sqlite';


if (navigator.userAgentData.platform === 'Windows') {
    /* Pinning a folder is not available on Windows. */
    assert.throws(() => pinFolder('C:\\', 3), Error);
    tjs.exit(0);
}

// A database opened at a name inside a pinned folder keeps that name, and SQLite
// reaches it and its journals through the folder's descriptor: with the folder
// renamed and a link to another folder put at its path, a write transaction's
// journal, a WAL database's -wal and -shm, and every read stay in the pinned
// folder. The control is a connection opened by path after the rename, which
// reaches the other folder. Its locks are the ones a connection by path takes.

// Resolved: SQLite resolves the links on a name outside the pinned folder.
// TJS_PIN_FOLDER_ROOT puts the folders on another volume.
const base = tjs.env.TJS_PIN_FOLDER_ROOT ?? tjs.tmpDir;
const root = await tjs.realPath(await tjs.makeTempDir(path.join(base, 'tjs-pin-folder-XXXXXX')));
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

assert.throws(() => pinFolder('relative', 3), TypeError);
assert.throws(() => pinFolder(folder, -1), TypeError);
const notAFolder = await tjs.open(path.join(folder, 'x.db'), 'r');

assert.throws(() => pinFolder(folder, notAFolder.fileno()), Error, 'a file is not a folder');
await notAFolder.close();

const handle = await tjs.open(folder, 'r');

assert.eq(pinFolder(folder, handle.fileno()), true, 'the folder is pinned');
assert.eq(pinFolder(folder + '/', handle.fileno()), true, 'the same folder again');
assert.throws(() => pinFolder(other, handle.fileno()), Error, 'one folder per process');
await handle.close();

const db = new Database(path.join(folder, 'x.db'), {});
const named = db.prepare('PRAGMA database_list').all().find(row => row.name === 'main').file;

assert.eq(named, path.join(folder, 'x.db'), 'the name is kept as given');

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

const moveAwayAndLink = async () => {
    await tjs.rename(folder, away);
    await tjs.symlink(other, folder);
};
const moveBack = async () => {
    await tjs.remove(folder);
    await tjs.rename(away, folder);
};

await moveAwayAndLink();

assert.eq(
    await elsewhere(`
        const db = new Database(${byPath}, { readOnly: true });
        console.log(db.prepare('SELECT group_concat(v) AS v FROM t').all()[0].v);
        db.close();`),
    'OTHER',
    'control: a connection by path in another process opens the other folder',
);
assert.eq(rows(db), 'PICKED', 'a read stays in the pinned folder');
db.exec('BEGIN IMMEDIATE');
db.exec("INSERT INTO t VALUES ('DURING')");
assert.ok(await exists(path.join(away, 'x.db-journal')), 'the journal is made in the pinned folder');
assert.ok(!(await exists(path.join(other, 'x.db-journal'))), 'and not in the other');
db.exec('COMMIT');
assert.ok(!(await exists(path.join(away, 'x.db-journal'))), 'and removed from it');
db.exec('PRAGMA journal_mode = WAL');
db.exec("INSERT INTO t VALUES ('WAL')");
assert.ok(await exists(path.join(away, 'x.db-wal')) && await exists(path.join(away, 'x.db-shm')), 'the -wal and -shm are in the pinned folder');
assert.ok(!(await exists(path.join(other, 'x.db-wal'))), 'and not in the other');
await moveBack();
assert.eq(rows(db), 'PICKED|DURING|WAL');
db.exec('PRAGMA journal_mode = DELETE');
db.close();

// A name outside the pinned folder is opened as it was before the pin.
const after = new Database(path.join(other, 'x.db'), { readOnly: true });

assert.eq(rows(after), 'OTHER', 'the other database is as it was');
after.close();

const outside = new Database(path.join(other, 'z.db'));

outside.exec('CREATE TABLE u (v); INSERT INTO u VALUES (1)');
assert.eq(outside.prepare('PRAGMA database_list').all()[0].file, path.join(other, 'z.db'));
outside.close();

// A name below the pinned folder, not directly inside it, is reached by its path.
await tjs.makeDir(path.join(folder, 'below'));
const below = new Database(path.join(folder, 'below', 'y.db'));

below.exec('CREATE TABLE u (v)');
assert.eq(below.prepare('PRAGMA database_list').all()[0].file, path.join(folder, 'below', 'y.db'));
below.close();

await tjs.remove(root, { recursive: true });
