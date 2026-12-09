import assert from 'tjs:assert';
import path from 'tjs:path';
import { Database, mapFolderFlush, pinFolder, unmapFolderFlush } from 'tjs:sqlite';


if (navigator.userAgentData.platform === 'Windows') {
    /* Mapping a folder's flush is not available on Windows. */
    assert.throws(() => mapFolderFlush('C:\\a', 'C:\\b'), Error);
    assert.throws(() => unmapFolderFlush('C:\\a'), Error);
    tjs.exit(0);
}

// SQLite flushes the folder of a journal it has just made by opening the folder by
// name. The recorder (tests/fixtures/sqlite-test-ext.c) sits under that flush, put
// in place before the first mapFolderFlush, so it is handed the name each flush
// opens: a mapped folder's flush must open the name it is mapped to, and nothing
// else may move (the database's rows, where its journal is made). The controls
// are the same write in a folder not in the map, and in the mapped folder before
// the map and after unmapFolderFlush.

const extension = navigator.userAgentData.platform === 'macOS' ? './build/libsqlite-test.dylib' : './build/libsqlite-test.so';
const recorder = new Database();

recorder.loadExtension(extension, 'sqlite_test_record_folder_flushes_init');

const flushes = () => recorder.prepare('SELECT folder_flushes() AS f').all()[0].f.split('\n').filter(Boolean).map(name => path.dirname(name));

const root = await tjs.realPath(await tjs.makeTempDir(path.join(tjs.tmpDir, 'tjs-folder-flush-XXXXXX')));
const named = path.join(root, 'named');
const real = path.join(root, 'real');
const other = path.join(root, 'other');

for (const folder of [ named, real, other ]) {
    await tjs.makeDir(folder);
}

const listing = async folder => {
    const names = [];

    for await (const entry of await tjs.readDir(folder)) {
        names.push(entry.name);
    }

    return names.sort().join(',');
};

// One write transaction in a rollback journal: its journal is made, synced (with
// the flush of its folder) and deleted at the commit.
const write = (dbPath, value) => {
    const db = new Database(dbPath);

    db.exec('PRAGMA journal_mode = DELETE');
    db.exec('CREATE TABLE IF NOT EXISTS t (v)');
    flushes();
    db.exec(`BEGIN; INSERT INTO t VALUES ('${value}'); COMMIT`);

    const seen = flushes();
    const rows = db.prepare('SELECT group_concat(v, \'|\') AS v FROM t').all()[0].v;

    db.close();

    return { seen, rows };
};
const flushedOnlyAs = (seen, folder) => {
    assert.ok(seen.length > 0, 'the write flushed its journal\'s folder');
    assert.eq(seen.filter(f => f !== folder).join(','), '', `every flush opens ${folder}`);
};

// Control: not mapped, the folder is flushed by its own name.
let r = write(path.join(named, 'x.db'), 'a');

flushedOnlyAs(r.seen, named);

// Mapped: the flush opens the name it is mapped to; the rows and the journal stay.
mapFolderFlush(named, real);
r = write(path.join(named, 'x.db'), 'b');
flushedOnlyAs(r.seen, real);
assert.eq(r.rows, 'a|b');
assert.eq(await listing(real), '', 'nothing is made in the folder it is flushed as');
assert.eq(await listing(named), 'x.db');

// A folder not in the map: SQLite's own flush.
r = write(path.join(other, 'y.db'), 'c');
flushedOnlyAs(r.seen, other);

// The same pair again (trailing slashes too) is counted; another name, or a name
// that is not an absolute path, is refused.
mapFolderFlush(named, real);
mapFolderFlush(`${named}/`, `${real}//`);
assert.throws(() => mapFolderFlush(named, other), Error);
assert.throws(() => mapFolderFlush('relative', real), TypeError);
assert.throws(() => mapFolderFlush(named, 'relative'), TypeError);
assert.throws(() => mapFolderFlush(`${named}\0x`, real), TypeError);
assert.throws(() => unmapFolderFlush('relative'), TypeError);

// Each map is undone by its own unmap: with three maps (one above, two here), two
// unmaps leave the folder mapped (two users of one folder, each undoing its own).
assert.eq(unmapFolderFlush(named), true);
assert.eq(unmapFolderFlush(`${named}/`), true);
r = write(path.join(named, 'x.db'), 'b2');
flushedOnlyAs(r.seen, real);

// Unmapped with the last one: its own name again.
assert.eq(unmapFolderFlush(named), true);
assert.eq(unmapFolderFlush(named), false);
r = write(path.join(named, 'x.db'), 'd');
flushedOnlyAs(r.seen, named);

// A full map is refused; an entry let go makes room.
const mapped = [];

for (let i = 0; i < 16; i++) {
    mapped.push(path.join(root, `m${i}`));
    mapFolderFlush(mapped[i], real);
}

assert.throws(() => mapFolderFlush(path.join(root, 'm16'), real), Error);
assert.eq(unmapFolderFlush(mapped[0]), true);
mapFolderFlush(path.join(root, 'm16'), real);

for (const folder of [ ...mapped.slice(1), path.join(root, 'm16') ]) {
    assert.eq(unmapFolderFlush(folder), true);
}

// macOS: a database opened at a name inside its folder's identity name (volfs)
// keeps that name, and the folder is flushed through it, unless mapped to the
// folder's path.
if (navigator.userAgentData.platform === 'macOS') {
    const st = await tjs.stat(named);
    const byIdentity = `/.vol/${st.dev}/${st.ino}`;
    let volfs = true;

    try {
        await tjs.stat(byIdentity);
    } catch {
        volfs = false;
    }

    if (volfs) {
        r = write(`${byIdentity}/x.db`, 'e');
        flushedOnlyAs(r.seen, byIdentity);
        mapFolderFlush(byIdentity, named);
        r = write(`${byIdentity}/x.db`, 'f');
        flushedOnlyAs(r.seen, named);
        assert.eq(r.rows, 'a|b|b2|d|e|f');
        assert.eq(unmapFolderFlush(byIdentity), true);
    }
}

// A pin SQLite refuses part-way puts back each system call it had replaced and
// leaves every other as it is: the map, and the recorder under it, stay in place
// (the recorder is how the flushes below are seen at all). The fixture refuses one
// replacement of the call it is given. Last in this file: the control pins.
recorder.loadExtension(extension, 'sqlite_test_fail_system_call_init');
mapFolderFlush(named, real);

const pinned = await tjs.open(other, 'r');

for (const refusedCall of [ 'openDirectory', 'open' ]) {
    recorder.prepare('SELECT fail_next_system_call(?)').all(refusedCall);
    assert.throws(() => pinFolder(other, pinned.fileno()), Error, `a pin refused at ${refusedCall}`);
    r = write(path.join(named, 'x.db'), `mapped-${refusedCall}`);
    flushedOnlyAs(r.seen, real);
    r = write(path.join(other, 'y.db'), `unpinned-${refusedCall}`);
    flushedOnlyAs(r.seen, other);
}

assert.eq(unmapFolderFlush(named), true);
assert.eq(pinFolder(other, pinned.fileno()), true, 'control: with nothing refused the folder is pinned');
await pinned.close();
r = write(path.join(other, 'y.db'), 'pinned');
assert.eq(r.rows, 'c|unpinned-openDirectory|unpinned-open|pinned');

recorder.close();
await tjs.remove(root, { recursive: true });
