import core from 'tjs:internal/core';
const sqlite3 = core.sqlite3;
const SQLITE_INTERRUPT = 9;
const SQLITE_BUSY = 5;

let controllers;
let runDatabaseSync;

function busyError() {
    return Object.assign(new Error('Database is busy with another operation'), { errno: SQLITE_BUSY });
}

// Every connection refuses ATTACH (see tjs_sqlite3_authorizer), which also
// refuses SQL-level VACUUM INTO. vacuumInto is the one way to write a copy.
function checkVacuumTarget(path) {
    if (typeof path !== 'string' || path.length === 0 || path.includes('\0')) {
        throw new TypeError('A VACUUM INTO destination must be a non-empty path without NUL characters');
    }
}

// The folder, its identity and the entry name vacuumIntoFolder takes; the
// identity as BigInts, spelled as mainFileIdentity spells a file's.
function checkExportFolder(folder, identity, name) {
    if (typeof folder !== 'string' || !folder.startsWith('/') || folder.includes('\0')) {
        throw new TypeError('An export folder must be an absolute path without NUL characters');
    }

    if (typeof name !== 'string' || name.length === 0 || name.includes('/') || name.includes('\0') ||
        name === '.' || name === '..') {
        throw new TypeError('An export must be named by one entry of its folder');
    }

    // A BigInt, a safe integer or a decimal string (a 64-bit identity in JSON).
    const whole = value => typeof value === 'bigint' || Number.isSafeInteger(value) ||
        (typeof value === 'string' && /^-?[0-9]{1,20}$/.test(value));

    if (identity === null || typeof identity !== 'object' || !whole(identity.dev) || !whole(identity.ino)) {
        throw new TypeError('An export folder needs its identity, { dev, ino }');
    }

    return { dev: BigInt.asIntN(64, BigInt(identity.dev)), ino: BigInt.asUintN(64, BigInt(identity.ino)) };
}

class Database {
    #handle;
    #syncDepth = 0;
    #activeOperation;

    static {
        runDatabaseSync = (database, operation) => database.#runSync(operation);
    }

    #runSync(operation) {
        if (this.#activeOperation) {
            throw busyError();
        }

        // Parameter getters and transaction callbacks can re-enter JavaScript.
        // They must not start threaded work before the synchronous call returns.
        this.#syncDepth++;

        try {
            return operation();
        } finally {
            this.#syncDepth--;
        }
    }

    constructor(dbName = ':memory:', options = { create: true, readOnly: false }) {
        let flags = 0;

        if (options.create) {
            flags |= sqlite3.SQLITE_OPEN_CREATE;
        }

        if (options.readOnly) {
            flags |= sqlite3.SQLITE_OPEN_READONLY;
        } else {
            flags |= sqlite3.SQLITE_OPEN_READWRITE;
        }

        this.#handle = sqlite3.open(dbName, flags);
    }

    close() {
        return this.#runSync(() => {
            if (this.#handle) {
                sqlite3.close(this.#handle);
                this.#handle = null;
            }
        });
    }

    [Symbol.dispose]() {
        this.close();
    }

    exec(sql) {
        return this.#runSync(() => {
            if (!this.#handle) {
                throw new Error('Invalid DB');
            }

            sqlite3.exec(this.#handle, sql);
        });
    }

    async allAsync(sql, params = [], options = {}) {
        if (this.#activeOperation || this.#syncDepth !== 0) {
            throw busyError();
        }

        if (!this.#handle) {
            throw new Error('Invalid DB');
        }

        const handle = this.#handle;
        const activeOperation = { interruptOrigin: null };

        this.#activeOperation = activeOperation;
        let signal;

        const onAbort = () => {
            if (!activeOperation.interruptOrigin) {
                activeOperation.interruptOrigin = 'signal';
            }

            sqlite3.cancel_async(handle);
            sqlite3.interrupt(handle);
        };

        try {
            signal = options?.signal;

            if (signal?.aborted) {
                throw new Error('Aborted');
            }

            signal?.addEventListener('abort', onAbort, { once: true });

            if (signal?.aborted) {
                throw new Error('Aborted');
            }

            return await sqlite3.async_all(handle, sql, params);
        } catch (error) {
            if (activeOperation.interruptOrigin === 'signal' && error?.errno === SQLITE_INTERRUPT) {
                throw new Error('Aborted', { cause: error });
            }

            throw error;
        } finally {
            try {
                signal?.removeEventListener('abort', onAbort);
            } finally {
                this.#activeOperation = undefined;
            }
        }
    }

    interrupt() {
        if (this.#handle) {
            if (this.#activeOperation && !this.#activeOperation.interruptOrigin) {
                this.#activeOperation.interruptOrigin = 'direct';
            }

            sqlite3.interrupt(this.#handle);
        }
    }

    setQueryDeadline(ms) {
        return this.#runSync(() => {
            if (!this.#handle) {
                throw new Error('Invalid DB');
            }

            sqlite3.set_query_deadline(this.#handle, ms);
        });
    }

    clearQueryDeadline() {
        return this.#runSync(() => {
            if (!this.#handle) {
                throw new Error('Invalid DB');
            }

            sqlite3.clear_query_deadline(this.#handle);
        });
    }

    prepare(sql) {
        return this.#runSync(() => {
            if (!this.#handle) {
                throw new Error('Invalid DB');
            }

            return new Statement(sqlite3.prepare(this.#handle, sql), this);
        });
    }

    // Code for transactions is largely copied from better-sqlite3 and Bun
    // https://github.com/JoshuaWise/better-sqlite3/blob/master/lib/methods/transaction.js
    // https://github.com/oven-sh/bun/blob/main/src/js/bun/sqlite.ts

    get inTransaction() {
        return this.#runSync(() => {
            if (!this.#handle) {
                return false;
            }

            return sqlite3.in_transaction(this.#handle);
        });
    }

    /**
     * Which file this connection's main database is open on, read from
     * SQLite's own descriptor (handle on Windows), not from its name: `{ dev,
     * ino }` as BigInts. Unix: the descriptor's `st_dev` (signed, as a macOS
     * `dev_t` is) and `st_ino`. Windows: the volume serial and the 128-bit
     * file id (FileIdInfo), or on FAT32 and exFAT the 32-bit volume serial and
     * the 64-bit file index. A program that checked a file by name before the
     * open compares this with what it found, to know the open reached that
     * file and not one put at the name since. Throws for a database with no
     * file, such as `:memory:`.
     */
    mainFileIdentity() {
        return this.#runSync(() => {
            if (!this.#handle) {
                throw new Error('Invalid DB');
            }

            const { dev, inoHigh, inoLow } = sqlite3.main_file_identity(this.#handle);

            return { dev, ino: (inoHigh << 64n) | inoLow };
        });
    }

    transaction(fn) {
        if (typeof fn !== 'function') {
            throw new TypeError('Expected first argument to be a function');
        }

        const db = this;
        const controller = getController(db);

        // Each version of the transaction function has these same properties.
        const properties = {
            default: { value: wrapTransaction(fn, db, controller.default) },
            deferred: { value: wrapTransaction(fn, db, controller.deferred) },
            immediate: { value: wrapTransaction(fn, db, controller.immediate) },
            exclusive: { value: wrapTransaction(fn, db, controller.exclusive) },
        };

        Object.defineProperties(properties.default.value, properties);
        Object.defineProperties(properties.deferred.value, properties);
        Object.defineProperties(properties.immediate.value, properties);
        Object.defineProperties(properties.exclusive.value, properties);

        // Return the default version of the transaction function.
        return properties.default.value;
    }

    loadExtension(file, entrypoint=undefined) {
        return this.#runSync(() => sqlite3.load_extension(this.#handle,file,entrypoint));
    }

    vacuumInto(path) {
        checkVacuumTarget(path);

        return this.#runSync(() => {
            if (!this.#handle) {
                throw new Error('Invalid DB');
            }

            sqlite3.vacuum_into(this.#handle, path);
        });
    }

    /**
     * VACUUM INTO a new file `name` made directly inside `folder`, reached
     * through one descriptor on the folder: the folder is opened with no link
     * followed anywhere on its path (macOS O_NOFOLLOW_ANY, Linux openat2's
     * RESOLVE_NO_SYMLINKS) and must be the folder `identity` names (`{ dev,
     * ino }`, as `mainFileIdentity` spells a file's). The file, made
     * exclusively (O_CREAT|O_EXCL|O_NOFOLLOW), and the journals SQLite keeps
     * for it are made, looked up and removed through that descriptor, whatever
     * is renamed or linked along the folder's path meanwhile. Returns the size
     * of the file written. A refusal made before anything was created in the
     * folder (no such open on this system, a folder that is not the one named,
     * a volume that locks a file by its path, a name that is not one entry)
     * throws an Error whose `code` is 'ERR_EXPORT_FOLDER_REFUSED'. Not
     * available on Windows.
     */
    vacuumIntoFolder(folder, identity, name) {
        const { dev, ino } = checkExportFolder(folder, identity, name);

        return this.#runSync(() => {
            if (!this.#handle) {
                throw new Error('Invalid DB');
            }

            return sqlite3.vacuum_into_folder(this.#handle, folder, dev, ino, name);
        });
    }
}

// Return the database's cached transaction controller, or create a new one.
const getController = db => {
    let controller = (controllers ||= new WeakMap()).get(db);

    if (!controller) {
        const shared = {
            commit: db.prepare('COMMIT'),
            rollback: db.prepare('ROLLBACK'),
            savepoint: db.prepare('SAVEPOINT `\t_bs3.\t`'),
            release: db.prepare('RELEASE `\t_bs3.\t`'),
            rollbackTo: db.prepare('ROLLBACK TO `\t_bs3.\t`'),
        };

        controller = {
            default: Object.assign({ begin: db.prepare('BEGIN') }, shared),
            deferred: Object.assign({ begin: db.prepare('BEGIN DEFERRED') }, shared),
            immediate: Object.assign({ begin: db.prepare('BEGIN IMMEDIATE') }, shared),
            exclusive: Object.assign({ begin: db.prepare('BEGIN EXCLUSIVE') }, shared),
        };

        controllers.set(db, controller);
    }

    return controller;
};

// Return a new transaction function by wrapping the given function.
const wrapTransaction = (fn, db, { begin, commit, rollback, savepoint, release, rollbackTo }) =>
    function transaction() {
        return runDatabaseSync(db, () => {
            let before, after, undo;

            if (db.inTransaction) {
                before = savepoint;
                after = release;
                undo = rollbackTo;
            } else {
                before = begin;
                after = commit;
                undo = rollback;
            }

            try {
                before.run();

                const result = Function.prototype.apply.call(fn, this, arguments);

                after.run();

                return result;
            } catch (ex) {
                if (db.inTransaction) {
                    undo.run();

                    if (undo !== rollback) {
                        after.run();
                    }
                }

                throw ex;
            }
        });
    };

class Statement {
    #stmt;
    #database;

    constructor(stmt, database) {
        this.#stmt = stmt;
        this.#database = database;
    }

    finalize() {
        return runDatabaseSync(this.#database, () => sqlite3.stmt_finalize(this.#stmt));
    }

    [Symbol.dispose]() {
        this.finalize();
    }

    toString() {
        return runDatabaseSync(this.#database, () => sqlite3.stmt_expand(this.#stmt));
    }

    all(...args) {
        if (args && args.length === 1 && typeof args[0] === 'object') {
            args = args[0];
        }

        return runDatabaseSync(this.#database, () => sqlite3.stmt_all(this.#stmt, args));
    }

    run(...args) {
        if (args && args.length === 1 && typeof args[0] === 'object') {
            args = args[0];
        }

        return runDatabaseSync(this.#database, () => sqlite3.stmt_run(this.#stmt, args));
    }
}


class AsyncDatabase {
    #handle;
    #tail = Promise.resolve();
    #closing = false;
    #closePromise;
    #activeOperation;

    constructor(dbName = ':memory:', options = { create: true, readOnly: false }) {
        let flags = 0;

        if (options.create) {
            flags |= sqlite3.SQLITE_OPEN_CREATE;
        }

        if (options.readOnly) {
            flags |= sqlite3.SQLITE_OPEN_READONLY;
        } else {
            flags |= sqlite3.SQLITE_OPEN_READWRITE;
        }

        this.#handle = sqlite3.open(dbName, flags);
    }

    #enqueue(operation, signal) {
        if (!this.#handle || this.#closing) {
            return Promise.reject(new Error('Invalid DB'));
        }

        const handle = this.#handle;
        const result = this.#tail.then(() => {
            if (signal) {
                return this.#runSignalled(handle, operation, signal);
            }

            return operation(handle);
        });

        // A rejected operation must not poison the per-connection FIFO.
        this.#tail = result.then(() => undefined, () => undefined);

        return result;
    }

    async #runSignalled(handle, operation, signal) {
        if (signal.aborted) {
            throw new Error('Aborted');
        }

        const activeOperation = { interruptOrigin: null };

        const onAbort = () => {
            if (!activeOperation.interruptOrigin) {
                activeOperation.interruptOrigin = 'signal';
            }

            // interrupt() alone is not enough: SQLite clears its interrupt
            // flag while no statement is active, discarding aborts that land
            // before the queued request starts stepping. cancel_async marks
            // the request itself so the worker rejects it before running.
            sqlite3.cancel_async(handle);
            sqlite3.interrupt(handle);
        };

        this.#activeOperation = activeOperation;

        try {
            signal.addEventListener('abort', onAbort, { once: true });

            if (signal.aborted) {
                throw new Error('Aborted');
            }

            return await operation(handle);
        } catch (error) {
            // Direct interrupt() calls retain their native SQLITE_INTERRUPT error.
            if (activeOperation.interruptOrigin === 'signal' && error?.errno === SQLITE_INTERRUPT) {
                throw new Error('Aborted', { cause: error });
            }

            throw error;
        } finally {
            try {
                signal.removeEventListener('abort', onAbort);
            } finally {
                if (this.#activeOperation === activeOperation) {
                    this.#activeOperation = undefined;
                }
            }
        }
    }

    #parseOperationArgs(args) {
        let options;
        const optionsCandidate = args[1];

        // Preserve a legacy Uint8Array positional parameter while accepting
        // the incumbent's run/all(sql, params, options) call shape.
        if (args.length === 2 && optionsCandidate !== null && typeof optionsCandidate === 'object' &&
            !(optionsCandidate instanceof Uint8Array)) {
            options = args.pop();
        }

        if (options && args.length === 1 && args[0] === undefined) {
            args = [];
        } else if (args.length === 1 && typeof args[0] === 'object') {
            args = args[0];
        }

        return { params: args, signal: options?.signal };
    }

    run(sql, ...args) {
        const { params, signal } = this.#parseOperationArgs(args);

        return this.#enqueue(handle => sqlite3.async_run(handle, sql, params), signal);
    }

    all(sql, ...args) {
        const { params, signal } = this.#parseOperationArgs(args);

        return this.#enqueue(handle => sqlite3.async_all(handle, sql, params), signal);
    }

    interrupt() {
        if (this.#handle) {
            if (this.#activeOperation && !this.#activeOperation.interruptOrigin) {
                this.#activeOperation.interruptOrigin = 'direct';
            }

            sqlite3.interrupt(this.#handle);
        }
    }

    vacuumInto(path, options) {
        try {
            checkVacuumTarget(path);
        } catch (error) {
            return Promise.reject(error);
        }

        return this.#enqueue(handle => sqlite3.async_vacuum_into(handle, path), options?.signal);
    }

    close() {
        if (this.#closePromise) {
            return this.#closePromise;
        }

        if (!this.#handle) {
            return Promise.resolve();
        }

        const handle = this.#handle;

        this.#closing = true;

        const close = this.#tail.then(() => sqlite3.close(handle));

        this.#closePromise = close.then(() => {
            this.#handle = null;
        }, error => {
            this.#closing = false;
            this.#closePromise = undefined;
            throw error;
        });
        this.#tail = this.#closePromise.then(() => undefined, () => undefined);

        return this.#closePromise;
    }

    [Symbol.asyncDispose]() {
        return this.close();
    }
}


/**
 * Pins the folder `path` names to `fd`, an open descriptor on that folder.
 * From then on every database this process opens at a name directly inside
 * `path`, and the -journal, -wal and -shm SQLite keeps beside it, are reached
 * through a duplicate of `fd`: renaming the folder, or putting a link at its
 * path, after this call sends none of them anywhere else, and the database
 * keeps the name it was opened by. Pin before opening the database. One
 * folder per process: pinning the same folder again does nothing, another
 * throws. Returns true once the folder is pinned, and false, with nothing
 * changed, on a volume whose locks name the database by its path (on macOS:
 * AFP and SMB volumes, and volumes without POSIX locks). Not available on
 * Windows.
 */
function pinFolder(path, fd) {
    if (typeof path !== 'string' || !path.startsWith('/') || path.includes('\0')) {
        throw new TypeError('A pinned folder must be an absolute path without NUL characters');
    }

    if (!Number.isInteger(fd) || fd < 0) {
        throw new TypeError('A pinned folder needs the descriptor of that folder');
    }

    return sqlite3.pin_folder(path, fd);
}

/**
 * Holds the folder `path` names through `identityName`, the name the system
 * gives that folder by its identity (`/.vol/<dev>/<ino>` on macOS). From then
 * on every database this process opens at a name directly inside `path`, and
 * the -journal, -wal and -shm SQLite keeps beside it, are opened, looked up and
 * removed through `identityName`: renaming the folder, or putting a link at its
 * path, after this call sends none of them anywhere else. SQLite keeps the
 * names as given, the database's and the journal names it derives from it, so
 * the database's name is the one it was opened by. SQLite's flush of the folder
 * after it makes or removes a journal opens the folder by `path`, as for a
 * database opened by path. Look the folder up by `identityName` and check it is
 * the folder `path` names before holding it: this call does not look it up, and
 * opens in a folder the name does not lead to fail. Each database's open picks
 * its locking from its own name under `identityName`, as SQLite does for a
 * database opened at that name: none on a read-only volume, POSIX locks
 * otherwise. Pin before opening the database. One folder per process: the same
 * folder and name again does nothing, another throws. Returns true once the
 * folder is held. macOS only.
 */
function pinFolderByIdentity(path, identityName) {
    if (typeof path !== 'string' || !path.startsWith('/') || path.includes('\0')) {
        throw new TypeError('A pinned folder must be an absolute path without NUL characters');
    }

    if (typeof identityName !== 'string' || identityName.includes('\0')) {
        throw new TypeError('A pinned folder needs the name the system gives it by its identity');
    }

    return sqlite3.pin_folder_by_identity(path, identityName);
}

const absoluteFolder = path => typeof path === 'string' && path.startsWith('/') && !path.includes('\0');

/**
 * SQLite flushes the folder of a journal it has just made (and of one it
 * deletes under synchronous=EXTRA) by opening the folder by name: the journal's
 * name up to its last "/". After this call, that flush, for a journal named
 * inside `folder`, opens `flushedAs` by name instead, read-only, as it would
 * for a database opened at a name inside `flushedAs`; nothing else SQLite does
 * changes. For a database opened at a name inside a folder named by its
 * identity (/.vol/<dev>/<ino> on macOS), with `flushedAs` the folder's path.
 * Map before opening the database. Each map is counted, so two users of one
 * folder can each map it and undo their own: the same pair again adds one, and
 * the folder is flushed by its own name again once every map of it is undone.
 * `folder` already mapped to another name, or a full map (16 folders), throws.
 * Not available on Windows.
 */
function mapFolderFlush(folder, flushedAs) {
    if (!absoluteFolder(folder) || !absoluteFolder(flushedAs)) {
        throw new TypeError('A folder and the name it is flushed as must be absolute paths without NUL characters');
    }

    sqlite3.map_folder_flush(folder, flushedAs);
}

/**
 * Undoes one `mapFolderFlush(folder, ...)`; with the last one, the folder is
 * flushed by its own name again. Returns whether it was mapped. Not available
 * on Windows.
 */
function unmapFolderFlush(folder) {
    if (!absoluteFolder(folder)) {
        throw new TypeError('A folder must be an absolute path without NUL characters');
    }

    return sqlite3.unmap_folder_flush(folder);
}

export { AsyncDatabase, Database, mapFolderFlush, pinFolder, pinFolderByIdentity, unmapFolderFlush };
