import assert from 'tjs:assert';
import path from 'tjs:path';
import { Database, pinFolder } from 'tjs:sqlite';


// mainFileIdentity reads the file SQLite's own descriptor (handle on Windows)
// holds, never the name. The control: on Unix, a file renamed over the
// database's name after the open leaves the connection's identity where it
// was, while a stat of the name, and a second connection opened by it, now
// answer the other file.

const isWindows = navigator.userAgentData.platform === 'Windows';
const root = await tjs.realPath(await tjs.makeTempDir(path.join(tjs.tmpDir, 'tjs-main-file-identity-XXXXXX')));
const picked = path.join(root, 'x.db');
const other = path.join(root, 'other.db');
const seed = (target, value) => {
    const db = new Database(target);

    db.exec(`CREATE TABLE t (v TEXT); INSERT INTO t VALUES ('${value}')`);
    db.close();
};
const same = (a, b) => a.dev === b.dev && a.ino === b.ino;
// A stat as the runtime gives it, read the way the identity spells it (Unix).
const statIdentity = async (target) => {
    const st = await tjs.stat(target);

    return { dev: BigInt.asIntN(64, BigInt(st.dev)), ino: BigInt(st.ino) };
};

seed(picked, 'PICKED');
seed(other, 'OTHER');

const db = new Database(picked);
const opened = db.mainFileIdentity();

assert.eq(typeof opened.dev, 'bigint');
assert.eq(typeof opened.ino, 'bigint');
assert.ok(opened.ino !== 0n, 'a file number');
assert.ok(same(db.mainFileIdentity(), opened), 'the same answer again');

const otherDb = new Database(other, { readOnly: true });

assert.ok(!same(otherDb.mainFileIdentity(), opened), 'another file, another identity');
otherDb.close();

if (!isWindows) {
    assert.ok(same(await statIdentity(picked), opened), 'the file at its name when it was opened');

    // The name now holds the other file; the connection still holds the first.
    await tjs.rename(other, picked);
    assert.ok(same(db.mainFileIdentity(), opened), 'the descriptor, not the name');
    assert.ok(!same(await statIdentity(picked), opened), 'control: the name answers the other file');

    const byName = new Database(picked, { readOnly: true });

    assert.eq(byName.prepare('SELECT v FROM t').all()[0].v, 'OTHER');
    assert.ok(same(byName.mainFileIdentity(), await statIdentity(picked)), 'a new open reaches what the name holds');
    byName.close();
}

// A second name of the same file is the same file; a third file is another.
const third = path.join(root, 'third.db');
const alias = path.join(root, 'alias.db');

seed(third, 'THIRD');
await tjs.link(third, alias);
const viaName = new Database(third, { readOnly: true });
const viaAlias = new Database(alias, { readOnly: true });

assert.ok(same(viaAlias.mainFileIdentity(), viaName.mainFileIdentity()), 'two names, one file');
assert.ok(!same(viaName.mainFileIdentity(), opened), 'and not the first file');
if (!isWindows) {
    assert.ok(same(viaName.mainFileIdentity(), await statIdentity(third)), 'the file a stat of its name finds');
}
viaName.close();
viaAlias.close();
db.close();

assert.throws(() => db.mainFileIdentity(), Error, 'a closed connection');
const memory = new Database(':memory:');

assert.throws(() => memory.mainFileIdentity(), Error, 'no file behind :memory:');
memory.close();

// Inside a pinned folder (Unix): the pinned VFS opens files with the unix VFS's
// own xOpen, and the identity is read the same way.
if (!isWindows) {
    const folder = path.join(root, 'pinned');

    await tjs.makeDir(folder);
    seed(path.join(folder, 'y.db'), 'PINNED');
    const handle = await tjs.open(folder, 'r');

    const wasPinned = pinFolder(folder, handle.fileno());

    await handle.close();
    const pinned = new Database(path.join(folder, 'y.db'), { readOnly: true });

    assert.eq(typeof wasPinned, 'boolean');
    assert.ok(same(pinned.mainFileIdentity(), await statIdentity(path.join(folder, 'y.db'))), 'through the pinned folder');
    assert.ok(!same(pinned.mainFileIdentity(), opened), 'and not another file');
    pinned.close();
}

await tjs.remove(root, { recursive: true });
