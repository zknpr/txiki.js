/// <reference lib="esnext.disposable" />

/**
 * SQLite3 module.
 *
 * This module borrows a lot of inspiration from [better-sqlite3](https://github.com/WiseLibs/better-sqlite3) and
 * the [Bun sqlite module](https://bun.sh/docs/api/sqlite).
 *
 * ```js
 * import { Database } from 'tjs:sqlite';
 *
 * const db = new Database(':memory:');
 * db.exec('CREATE TABLE greetings (message TEXT)');
 * const ins = db.prepare('INSERT INTO greetings (message) VALUES (?)');
 * ins.run('Hello world!');
 * const rows = db.prepare('SELECT * FROM greetings').all();
 * console.log(rows); // [{ message: 'Hello world!' }]
 * db.close();
 * ```
 *
 * @module tjs:sqlite
 */
declare module 'tjs:sqlite'{
    export interface IStatement extends Disposable {
        /**
         * Runs the SQL statement, ignoring the result. This is commonly used for
         * CREATE, INSERT and statement of that sort.
         *
         * @param args The bound parameters for the statement.
         */
        run(...args: any[]): void;

        /**
         * Runs the SQL statement, returning an array of objects with the name of the
         * columns and matching values.
         *
         * @param args The bound parameters for the statement.
         */
        all(...args: any[]): any[];

        /**
         * Free all resources associated with this statement. No other function
         * can be called on it afterwards. Idempotent.
         *
         * Aliased as `Symbol.dispose`, so `using stmt = db.prepare(...)`
         * finalizes the statement at scope exit.
         */
        finalize(): void;

        /**
         * Stringify the statement by expanding the SQL query.
         */
        toString(): string;
    }

    export interface IDatabaseOptions {
        /**
         * Whether the database needs to be created if it doesn't exist.
         * Defaults to `true`.
         */
        create?: boolean;

        /**
         * Whether the database should be open in read-only mode or not.
         * Defaults to `false`.
         */
        readOnly?: boolean;
    }

    export interface ITransaction extends Function {
        deferred: Function;
        immediate: Function;
        exclusive: Function;
    }

    export class Database {
        /**
         * Opens a SQLite database.
         *
         * @param dbName The path of the database. Defaults to `:memory:`, which
         * opens an in-memory database.
         * @param options Options when opening the database.
         */
        constructor(dbName?: string, options?: IDatabaseOptions);

        /**
         * Execute the given SQL statement(s).
         *
         * @param sql - The SQL statement(s) that will run.
         */
        exec(sql: string): void;

        /**
         * Execute one statement on the thread pool using this same connection,
         * preserving TEMP objects, in-memory data, and pending transactions.
         * Result values own their storage after the returned promise settles.
         *
         * Only one asynchronous operation may be active. Concurrent calls and
         * synchronous access, including prepared statements and close(), fail
         * with SQLITE_BUSY until settlement. Await before closing the database.
         * Calling this inside a synchronous transaction callback also rejects.
         * Cancellation of writes follows SQLite's transaction rollback rules.
         */
        allAsync(sql: string, params?: any, options?: IAsyncDatabaseOperationOptions): Promise<any[]>;

        /**
         * Interrupt any currently running operation on this database.
         * Calling this while no operation is running has no effect.
         */
        interrupt(): void;

        /**
         * Abort queries once the given duration has elapsed, including allAsync().
         *
         * @param ms - Deadline duration in milliseconds. Must be finite and nonnegative.
         */
        setQueryDeadline(ms: number): void;

        /** Disable the currently armed query deadline after active work settles. */
        clearQueryDeadline(): void;

        /**
         * Create a prepared statement, to run SQL queries.
         *
         * @param sql - The SQL query that will run.
         */
        prepare(sql: string): IStatement;

        /**
         * Wrap the given function so it runs in a [transaction](https://sqlite.org/lang_transaction.html).
         * When the (returned) function is invoked, it will start a new transaction. When the function returns,
         * the transaction will be committed. If an exception is thrown, the transaction will be rolled back.
         *
         * ```js
         * const ins = db.prepare('INSERT INTO test (txt, int) VALUES(?, ?)');
         * const insMany = db.transaction(datas => {
         *     for (const data of datas) {
         *         ins.run(data);
         *     }
         * });
         *
         * insMany([
         *     [ '1234', 1234 ],
         *     [ '4321', 4321 ],
         * ]);
         * ```
         * Transaction functions can be called from inside other transaction functions. When doing so,
         * the inner transaction becomes a [savepoint](https://www.sqlite.org/lang_savepoint.html). If an error
         * is thrown inside of a nested transaction function, the nested transaction function will roll back
         * to the state just before the savepoint. If the error is not caught in the outer transaction function,
         * this will cause the outer transaction function to roll back as well.
         *
         * Transactions also come with deferred, immediate, and exclusive versions:
         *
         * ```js
         * insertMany(datas); // uses "BEGIN"
         * insertMany.deferred(datas); // uses "BEGIN DEFERRED"
         * insertMany.immediate(datas); // uses "BEGIN IMMEDIATE"
         * insertMany.exclusive(datas); // uses "BEGIN EXCLUSIVE"
         * ```
         *
         * NOTE: This implementation was mostly taken from [better-sqlite3](https://github.com/WiseLibs/better-sqlite3/blob/6acc3fcebe469969aa29319714b187a53ada0934/docs/api.md#transactionfunction---function).
         *
         * @param fn - The function to be wrapped in a transaction.
         */
        transaction(fn: Function): ITransaction;

        /**
         * Whether the database currently has an open (uncommitted) transaction.
         * Returns `false` if the database is closed.
         */
        readonly inTransaction: boolean;

        /**
         * Which file the main database is open on, read from SQLite's own
         * descriptor (handle on Windows), not from its name. Unix: the
         * descriptor's `st_dev` (signed) and `st_ino`. Windows: the volume
         * serial and the 128-bit file id, or on FAT32 and exFAT the 32-bit
         * volume serial and the 64-bit file index. Throws for a database with
         * no file, such as `:memory:`.
         */
        mainFileIdentity(): { dev: bigint; ino: bigint };

        /**
         * Closes the database. No further operations can be performed afterwards.
         * Idempotent.
         *
         * Aliased as `Symbol.dispose`, so `using db = new Database(...)`
         * closes the database at scope exit.
         */
        close(): void;

        /**
         * Load an extension from file
         * @param file location of the shared library
         * @param entrypoint entrypoint, if left empty a guess is made by sqlite
         */
        loadExtension(file:string, entrypoint?:string): undefined;

        /**
         * Write a copy of the main database to `path` with `VACUUM main INTO`.
         *
         * Every connection refuses ATTACH and DETACH, including the ATTACH that
         * VACUUM INTO performs on its destination, so SQL-level VACUUM INTO is
         * refused. This method is the one exception: `path` is accepted only
         * for this statement, on the thread running it, while it runs.
         *
         * @param path Destination file; must not contain NUL characters.
         */
        vacuumInto(path: string): void;

        /**
         * `VACUUM main INTO` a new file `name` made directly inside `folder`,
         * reached through one descriptor on the folder. The folder is opened
         * with no link followed anywhere on its path (macOS `O_NOFOLLOW_ANY`,
         * Linux `openat2` with `RESOLVE_NO_SYMLINKS`) and must be the folder
         * `identity` names. The file, made exclusively
         * (`O_CREAT|O_EXCL|O_NOFOLLOW`), and the journals SQLite keeps for it
         * are made, looked up and removed through that descriptor, whatever is
         * renamed or linked along the folder's path meanwhile.
         *
         * A refusal made before anything was created in the folder throws an
         * Error whose `code` is `'ERR_EXPORT_FOLDER_REFUSED'`. Not available
         * on Windows.
         *
         * @param folder Absolute path of the folder.
         * @param identity The folder's device and inode, as `mainFileIdentity`
         *   spells a file's (BigInts, safe integers or decimal strings).
         * @param name One entry name: no `/`, not `.` or `..`.
         * @returns The size of the file written, in bytes.
         */
        vacuumIntoFolder(folder: string, identity: { dev: bigint | number | string, ino: bigint | number | string }, name: string): number;

    }
    export interface Database extends Disposable {}

    export interface IAsyncDatabaseOperationOptions {
        /** Abort the operation before it starts or interrupt it while running. */
        signal?: AbortSignal;
    }

    export class AsyncDatabase {
        /**
         * Opens a SQLite database whose operations execute on the thread pool.
         * Operations are executed in strict FIFO order per connection.
         *
         * @param dbName The path of the database. Defaults to `:memory:`.
         * @param options Options when opening the database.
         */
        constructor(dbName?: string, options?: IDatabaseOptions);

        /** Execute a statement, ignoring any result rows. */
        run(sql: string, params: any, options?: IAsyncDatabaseOperationOptions): Promise<void>;
        run(sql: string, ...args: any[]): Promise<void>;

        /** Execute a query and return its result rows. */
        all(sql: string, params: any, options?: IAsyncDatabaseOperationOptions): Promise<any[]>;
        all(sql: string, ...args: any[]): Promise<any[]>;

        /**
         * Interrupt the currently running operation. Calling this while no
         * operation is running has no effect.
         */
        interrupt(): void;

        /**
         * See `Database.vacuumInto`. Runs in FIFO order with the connection's
         * other operations; operations queued before or after it never see
         * the destination accepted.
         *
         * @param path Destination file; must not contain NUL characters.
         */
        vacuumInto(path: string, options?: IAsyncDatabaseOperationOptions): Promise<void>;

        /**
         * Wait for queued operations, then close the database. Idempotent.
         *
         * Aliased as `Symbol.asyncDispose`.
         */
        close(): Promise<void>;
    }
    export interface AsyncDatabase extends AsyncDisposable {}

    /**
     * Pins a folder: every database this process then opens at a name
     * directly inside `path`, and the `-journal`, `-wal` and `-shm` SQLite
     * keeps beside it, are reached through a duplicate of `fd`. Renaming the
     * folder, or putting a link at its path, after this call sends none of
     * them anywhere else, and the database keeps the name it was opened by.
     * Pin before opening the database. One folder per process: pinning the
     * same folder again does nothing, another throws.
     *
     * Not available on Windows, where it throws.
     *
     * @param path Absolute path of the folder; must not contain NUL characters.
     * @param fd An open descriptor on that folder. It is duplicated, so the
     * caller may close it afterwards.
     * @returns `true` once the folder is pinned; `false`, with nothing
     * changed, on a volume whose locks name the database by its path (on
     * macOS: AFP and SMB volumes, and volumes without POSIX locks).
     */
    export function pinFolder(path: string, fd: number): boolean;

    /**
     * Holds the folder `path` names through `identityName`, the name the system
     * gives that folder by its identity (`/.vol/<dev>/<ino>` on macOS). From then
     * on every database this process opens at a name directly inside `path`,
     * and the -journal, -wal and -shm SQLite keeps beside it, are opened, looked
     * up and removed through `identityName`, wherever the folder is moved to
     * and whatever is put at its path after this call. SQLite keeps the names as
     * given, so the database's name is the one it was opened by. SQLite's flush
     * of the folder after it makes or removes a journal opens the folder by
     * `path`. Look the folder up by `identityName` and check it is the folder
     * `path` names before holding it: this call does not look it up, and opens
     * in a folder the name does not lead to fail. Each database's open picks its
     * locking from its own name under `identityName`: none on a read-only
     * volume, POSIX locks otherwise. Pin before opening the database. One folder
     * per process: the same folder and name again does nothing, another throws.
     *
     * macOS only; elsewhere it throws.
     *
     * @param path Absolute path of the folder; must not contain NUL characters.
     * @param identityName The folder's identity name, `/.vol/<dev>/<ino>`.
     * @returns `true` once the folder is held.
     */
    export function pinFolderByIdentity(path: string, identityName: string): boolean;

    /**
     * SQLite flushes the folder of a journal it has just made (and of one it
     * deletes under synchronous=EXTRA) by opening the folder by name. After this
     * call, that flush, for a journal named inside `folder`, opens `flushedAs`
     * by name instead, read-only; nothing else SQLite does changes. For a
     * database opened inside a folder named by its identity (/.vol/<dev>/<ino>
     * on macOS), with `flushedAs` the folder's path. Map before opening the
     * database. Each map is counted: the same pair again adds one, and the folder
     * is flushed by its own name again once every map of it is undone. `folder`
     * already mapped to another name, or a full map (16 folders), throws. Not
     * available on Windows.
     */
    export function mapFolderFlush(folder: string, flushedAs: string): void;

    /**
     * Undoes one `mapFolderFlush(folder, ...)`; with the last one the folder is
     * flushed by its own name again. Returns whether the folder was mapped. Not
     * available on Windows.
     */
    export function unmapFolderFlush(folder: string): boolean;
}
