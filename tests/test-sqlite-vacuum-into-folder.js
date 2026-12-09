import assert from 'tjs:assert';
import path from 'tjs:path';
import { Database, mapFolderFlush, pinFolder } from 'tjs:sqlite';


const refusedFirst = (fn, why) => {
    let error;

    try {
        fn();
    } catch (e) {
        error = e;
    }

    assert.ok(error, why);
    assert.eq(error.code, 'ERR_EXPORT_FOLDER_REFUSED', `${why}: ${error.message}`);
};

if (navigator.userAgentData.platform === 'Windows') {
    /* Exporting into a held folder is not available on Windows. */
    const db = new Database();

    refusedFirst(() => db.vacuumIntoFolder('/a', { dev: 1n, ino: 1n }, 'x'), 'Windows');
    db.close();
    tjs.exit(0);
}

// vacuumIntoFolder writes the export through one descriptor on its folder, opened
// with no link followed on the folder's path and checked against the identity the
// caller names, and makes the export's own file exclusively, never through a link.
// The controls are vacuumInto by path, which follows a link at its target and on
// its folder's path, and writes into an empty file already at the name.
// The database is opened before anything is pinned or installed, as an app's is.
// The folder flush recorder (tests/fixtures/sqlite-test-ext.c) sits under SQLite's
// flush, put in place first, so it is handed every folder flushed by name.

const extension = navigator.userAgentData.platform === 'macOS' ? './build/libsqlite-test.dylib' : './build/libsqlite-test.so';
const recorder = new Database();

recorder.loadExtension(extension, 'sqlite_test_record_folder_flushes_init');

const flushes = () => recorder.prepare('SELECT folder_flushes() AS f').all()[0].f.split('\n').filter(Boolean).map(name => path.dirname(name));

const root = await tjs.realPath(await tjs.makeTempDir(path.join(tjs.tmpDir, 'tjs-vacuum-into-folder-XXXXXX')));
const src = path.join(root, 'src');
const dest = path.join(root, 'dest');
const other = path.join(root, 'other');

for (const folder of [ src, dest, other ]) {
    await tjs.makeDir(folder);
}

const exists = async (target) => {
    try {
        await tjs.lstat(target);

        return true;
    } catch (e) {
        assert.eq(e.code, 'ENOENT');

        return false;
    }
};
const listing = async folder => {
    const names = [];

    for await (const entry of await tjs.readDir(folder)) {
        names.push(entry.name);
    }

    return names.sort().join(',');
};
const writeText = async (target, text) => {
    const f = await tjs.open(target, 'wx');

    await f.write(new TextEncoder().encode(text));
    await f.close();
};
const readText = async target => new TextDecoder().decode(await tjs.readFile(target));
// A folder's identity as main_file_identity spells it.
const identityOf = async folder => {
    const st = await tjs.stat(folder);

    return { dev: BigInt.asIntN(64, BigInt(st.dev)), ino: BigInt(st.ino) };
};
const unguessable = () => `.sqlite-export-${Array.from(crypto.getRandomValues(new Uint8Array(16)), b => b.toString(16).padStart(2, '0')).join('')}`;
const rowsOf = target => {
    const copy = new Database(target, { readOnly: true });
    const rows = copy.prepare('SELECT count(*) AS n, min(v) AS first FROM t').all()[0];

    copy.close();

    return `${rows.n}:${rows.first}`;
};

const db = new Database(path.join(src, 'x.db'));

assert.eq(typeof db.vacuumIntoFolder, 'function', 'the runtime has vacuumIntoFolder');

db.exec(`CREATE TABLE t (v TEXT); INSERT INTO t VALUES ('A-ROW');
    WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 300)
    INSERT INTO t SELECT 'B' || hex(randomblob(2000)) FROM n`);
const expected = `301:A-ROW`;
const destId = await identityOf(dest);

// Controls, by path: a link at the target is followed, and so is a link on the
// folder's path; an empty file already at the name is written into.
await tjs.symlink(path.join(other, 'elsewhere'), path.join(dest, 'link'));
db.vacuumInto(path.join(dest, 'link'));
assert.eq(rowsOf(path.join(other, 'elsewhere')), expected, 'control: by path, the export is written where the link points');
await tjs.remove(path.join(other, 'elsewhere'));
await tjs.remove(path.join(dest, 'link'));
await writeText(path.join(dest, 'present'), '');
flushes();
db.vacuumInto(path.join(dest, 'present'));
assert.eq(rowsOf(path.join(dest, 'present')), expected, 'control: by path, a file already at the name is written into');
assert.ok(flushes().includes(dest), 'control: by path, the export\'s folder is flushed by its name');
await tjs.remove(path.join(dest, 'present'));
await tjs.symlink(dest, path.join(root, 'linked'));
db.vacuumInto(path.join(root, 'linked', 'by-path'));
assert.ok(await exists(path.join(dest, 'by-path')), 'control: by path, a link on the folder\'s path is followed');
await tjs.remove(path.join(dest, 'by-path'));

// A link at the export's name is refused wherever it points, and nothing is
// written through it.
await tjs.symlink(path.join(other, 'elsewhere'), path.join(dest, 'dangling'));
assert.throws(() => db.vacuumIntoFolder(dest, destId, 'dangling'), Error, 'a link to nothing at the name');
assert.ok(!(await exists(path.join(other, 'elsewhere'))), 'nothing is made where it points');
await writeText(path.join(other, 'kept'), 'KEEP');
await tjs.symlink(path.join(other, 'kept'), path.join(dest, 'to-file'));
assert.throws(() => db.vacuumIntoFolder(dest, destId, 'to-file'), Error, 'a link to a file at the name');
assert.eq(await readText(path.join(other, 'kept')), 'KEEP', 'the file it points to is untouched');

// A link already at the name of the export's journal, to nothing or to a file:
// the export is written, the link is gone afterwards, and nothing is made or
// written where it pointed. The control is vacuumInto by path with a link to
// nothing there, which fails and leaves the link.
for (const [ target, made ] of [ [ path.join(other, 'journal-elsewhere'), false ], [ path.join(other, 'journal-kept'), true ] ]) {
    if (made) {
        await writeText(target, 'KEEP');
    }

    const journaled = unguessable();
    const link = path.join(dest, `${journaled}-journal`);
    let written;

    await tjs.symlink(target, link);
    try {
        written = db.vacuumIntoFolder(dest, destId, journaled);
    } catch (e) {
        assert.ok(false, `an export beside a link at its journal's name: ${e.message}`);
    }

    assert.eq(written, (await tjs.lstat(path.join(dest, journaled))).size, 'the export is written beside a link at its journal\'s name');
    assert.eq(rowsOf(path.join(dest, journaled)), expected);
    assert.ok(!(await exists(link)), 'the link at the journal\'s name is gone');

    if (made) {
        assert.eq(await readText(target), 'KEEP', 'the file the journal link pointed to is untouched');
        await tjs.remove(target);
    } else {
        assert.ok(!(await exists(target)), 'nothing is made where the journal link pointed');
    }

    await tjs.remove(path.join(dest, journaled));
}

const byPath = unguessable();

await tjs.symlink(path.join(other, 'journal-elsewhere'), path.join(dest, `${byPath}-journal`));
assert.throws(() => db.vacuumInto(path.join(dest, byPath)), Error, 'control: by path, a link to nothing at the journal\'s name fails the export');
assert.ok(await exists(path.join(dest, `${byPath}-journal`)), 'control: and the link stays');
assert.ok(!(await exists(path.join(other, 'journal-elsewhere'))), 'control: nothing is made where it points');
await tjs.remove(path.join(dest, `${byPath}-journal`));
await tjs.remove(path.join(dest, byPath)).catch(() => {});

// Anything already at the name is refused: the file is made by this export only.
await writeText(path.join(dest, 'present'), '');
assert.throws(() => db.vacuumIntoFolder(dest, destId, 'present'), Error, 'an empty file at the name');
assert.eq(await readText(path.join(dest, 'present')), '', 'and it is left empty');
assert.eq(await listing(dest), 'dangling,present,to-file', 'nothing else was made');

// The folder must be the one named: another folder's identity, a folder put at
// the path since, a link on the path (to the right folder or another) are refused
// before anything is made.
refusedFirst(() => db.vacuumIntoFolder(dest, { dev: destId.dev, ino: destId.ino + 1n }, unguessable()), 'another identity');
refusedFirst(() => db.vacuumIntoFolder(path.join(root, 'linked'), destId, unguessable()), 'a link on the path to the folder named');
await tjs.rename(dest, `${dest}.away`);
await tjs.makeDir(dest);
refusedFirst(() => db.vacuumIntoFolder(dest, destId, unguessable()), 'another folder put at the path');
await tjs.remove(dest);
await tjs.symlink(other, dest);
refusedFirst(() => db.vacuumIntoFolder(dest, destId, unguessable()), 'a link to another folder put at the path');
assert.eq(await listing(other), 'kept', 'nothing was made through the link');
await tjs.remove(dest);
await tjs.rename(`${dest}.away`, dest);
assert.eq(await listing(dest), 'dangling,present,to-file', 'nothing was made in the folder');

// Arguments: an absolute folder and one entry name.
for (const name of [ '', 'a/b', '.', '..', 'a\0b' ]) {
    assert.throws(() => db.vacuumIntoFolder(dest, destId, name), TypeError, JSON.stringify(name));
}

assert.throws(() => db.vacuumIntoFolder('relative', destId, 'x'), TypeError);
assert.throws(() => db.vacuumIntoFolder(dest, { dev: destId.dev }, 'x'), TypeError);

// The export: a new file under its own name, its size returned, no journal left,
// and its folder never flushed by name.
flushes();
const name = unguessable();
const size = db.vacuumIntoFolder(dest, destId, name);
const made = await tjs.lstat(path.join(dest, name));

assert.ok(made.isFile, 'a regular file');
assert.eq(size, made.size, 'the size written');
assert.eq(rowsOf(path.join(dest, name)), expected);
assert.ok(!(await exists(path.join(dest, `${name}-journal`))), 'no journal is left');
assert.eq(flushes().filter(f => f === dest).join(','), '', 'the folder is not flushed by its name');
assert.eq(db.prepare('SELECT count(*) AS n FROM t').all()[0].n, 301, 'the connection goes on');
assert.eq(db.prepare('PRAGMA database_list').all().length, 1, 'nothing is left attached');

// The connection keeps its own VFS for what it opens by path afterwards.
db.vacuumInto(path.join(other, 'after'));
assert.eq(rowsOf(path.join(other, 'after')), expected, 'vacuumInto by path afterwards');

// With a folder pinned after the first export, and a flush map in place: exports
// into another folder and into the pinned folder itself, the pinned database's
// own journals untouched.
const pinned = path.join(root, 'pinned');

await tjs.makeDir(pinned);
const handle = await tjs.open(pinned, 'r');

assert.eq(pinFolder(pinned, handle.fileno()), true, 'a folder is pinned after an export');
await handle.close();
mapFolderFlush(other, root);

const pdb = new Database(path.join(pinned, 'p.db'));

pdb.exec("CREATE TABLE t (v TEXT); INSERT INTO t VALUES ('P')");
const second = unguessable();

assert.eq(db.vacuumIntoFolder(dest, destId, second), (await tjs.lstat(path.join(dest, second))).size);
assert.eq(rowsOf(path.join(dest, second)), expected);
const intoPinned = unguessable();

assert.ok(db.vacuumIntoFolder(pinned, await identityOf(pinned), intoPinned) > 0, 'into the pinned folder');
assert.eq(rowsOf(path.join(pinned, intoPinned)), expected);
const own = unguessable();

assert.ok(pdb.vacuumIntoFolder(pinned, await identityOf(pinned), own) > 0, 'a pinned database into its own folder');
pdb.exec("BEGIN; INSERT INTO t VALUES ('Q'); COMMIT");
assert.eq(pdb.prepare('SELECT group_concat(v, \'|\') AS v FROM t').all()[0].v, 'P|Q');
assert.eq(await listing(pinned), [ intoPinned, own, 'p.db' ].sort().join(','), 'no journal is left in the pinned folder');

pdb.close();
db.close();
recorder.close();
await tjs.remove(root, { recursive: true });
