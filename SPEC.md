# fourd-odbc: an ODBC driver for 4D

Status: specification for 0.1.0. Live test port: **19831**.

## 1. Why

4D's own ODBC driver is available for Windows x64 only; the last one for macOS was 18.6, and Apple silicon was ruled out. ODBC is also the one interface that reaches programs nobody will write a 4D plug-in for: Excel, LibreOffice, Tableau, R (`odbc`), Python (`pyodbc`), Power BI gateways, SQL Server linked servers.

This driver gives 4D a current ODBC driver on **macOS (arm64, x86_64), Linux (x86_64, arm64) and Windows x64**.

First users: someone on a Mac who wants 4D data in Excel or R; a Linux server that runs reports over a 4D database.

## 2. Scope

In 0.1: ODBC 3.80 driver, Core conformance plus the Level 1 and 2 functions that common programs call; forward-only cursors; full catalogue functions; DSN and DSN-less connections; Unicode.

Not in 0.1: scrollable or updatable cursors, bookmarks, asynchronous calls, a graphical set-up dialog, `SQLBulkOperations`, output parameters, Windows on ARM. Each returns `HYC00` or is reported as absent through `SQLGetInfo`/`SQLGetFunctions`; nothing pretends.

It must install next to 4D's own Windows driver without disturbing it: the driver's name is **`4D (fourd-odbc)`** and the file is `fourdodbc.dll` / `libfourdodbc.dylib` / `libfourdodbc.so`.

## 3. Architecture

C (C11), one shared library, CMake.

```
odbc_entry.c     exported functions, handle checks, W <-> UTF-8 conversion
handles.c        ENV, DBC, STMT, DESC; per-handle lock; diagnostics records
connect.c        connection strings, DSN lookup, SQLDriverConnect/SQLConnect
statement.c      prepare, execute, SQLParamData/SQLPutData, SQLMoreResults
fetch.c          SQLFetch/SQLFetchScroll(NEXT), binding, row arrays, SQLGetData in pieces
convert.c        SQL type <-> C type matrix
escape.c         {d}, {t}, {ts}, {fn}, {oj}, {escape}; "name" -> [name]
catalog.c        SQLTables, SQLColumns, SQLPrimaryKeys, SQLForeignKeys, SQLStatistics, SQLSpecialColumns, SQLGetTypeInfo
info.c           SQLGetInfo, SQLGetFunctions
```

- Unicode driver: only the `W` functions are exported plus the ones without text; the driver manager maps ANSI callers. `SQLWCHAR` is 2 bytes on Windows and with unixODBC, and 4 bytes with iODBC in some builds. One binary serves both managers on macOS: iODBC 3.52.14 and later agrees on the width with the driver through `SQLSetConnectAttr(1061)`, and for older ones the width is recognised in the first connection string. The suite runs through both. (Excel for Mac uses iODBC, Homebrew programs use unixODBC.)
- Handles start with a magic number; a freed or foreign handle gives `SQL_INVALID_HANDLE`, never a crash.

## 4. Connection

Connection string keys (case-insensitive), equal to DSN keys in `odbc.ini` / the registry:

`Driver`, `DSN`, `Server`, `Port`, `UID`, `PWD`, `ConnectTimeout`, `ReadTimeout`, `PageSize`, `ImageTypes`, `SSLMode`, `SSLCA`, `SSLCert`, `SSLKey`, `SSLHostname`, `Database` (accepted, ignored), `MaxVarchar` (default 4000, see types), `ObjectsAsJSON` (default 0), `TranslateQuotes` (default 1, see SQL), `StatementRollback` (default 1, see SQL). On Windows the `verify_` modes need `SSLCA`: OpenSSL is linked in and does not read the certificate store.

`SQLDriverConnect` with `SQL_DRIVER_NOPROMPT` and `COMPLETE` works without a window; if required keys are missing it returns `IM008` rather than prompting. The completed string returned to the program leaves `PWD` in only as ODBC requires, and it never reaches the log. `SQL_ATTR_LOGIN_TIMEOUT` and `SQL_ATTR_CONNECTION_TIMEOUT` override the keys. `SQL_ATTR_CONNECTION_DEAD` answers from the known state without a round trip.

## 5. Types

| 4D | ODBC SQL type | Default C type |
| --- | --- | --- |
| Boolean | `SQL_BIT` | `SQL_C_BIT` |
| Integer | `SQL_SMALLINT` | `SQL_C_SSHORT` |
| Long Integer | `SQL_INTEGER` | `SQL_C_SLONG` |
| Integer 64 bits | `SQL_BIGINT` | `SQL_C_SBIGINT` |
| Real | `SQL_DOUBLE` | `SQL_C_DOUBLE` |
| Alpha, UUID | `SQL_WVARCHAR(n)` | `SQL_C_WCHAR` |
| Text | `SQL_WLONGVARCHAR` | `SQL_C_WCHAR` |
| Date | `SQL_TYPE_DATE` | `SQL_C_TYPE_DATE` |
| Time | `SQL_TYPE_TIME`; hours over 23 give `22003` for the struct, text stays available | `SQL_C_TYPE_TIME` |
| BLOB, Picture | `SQL_LONGVARBINARY` | `SQL_C_BINARY` |
| Object | `SQL_LONGVARBINARY`, or JSON text with `ObjectsAsJSON=1` if the statement allows it | |

The result metadata carries no length for Alpha: report the catalogue's length when the column can be traced, otherwise `MaxVarchar`. An empty 4D date is NULL. `convert.c` implements every conversion of the ODBC matrix that applies, with `01004` on truncation, `22003` out of range, `22018` for bad text, and `SQLGetData` in repeated pieces for text and binary.

Parameters: all C types; `SQL_DATA_AT_EXEC`; arrays of parameters (`SQL_ATTR_PARAMSET_SIZE`) run as single executions with a status per row. `SQLDescribeParam` is reported as unsupported, because 4D cannot describe parameters.

## 6. SQL

`SQL_IDENTIFIER_QUOTE_CHAR` is a single character in ODBC, while 4D needs a pair. The driver reports `"` and rewrites `"name"` to `[name]` outside strings, comments and existing brackets. `SQL_ATTR_NOSCAN` turns escape processing off but not this rewrite, which has its own key, `TranslateQuotes`.

Escapes: date, time and timestamp literals; `{oj}`; `{escape}`; `{fn}` for the functions that 4D has, and only those are listed in `SQL_STRING_FUNCTIONS` and its relatives. Verify every one against 4D.

BI programs wrap queries as `SELECT * FROM (query) t`, which 4D cannot parse. `SQLGetInfo(SQL_SQL_CONFORMANCE, SQL_SUBQUERIES, …)` has to say so. As a fallback unwrap exactly the forms `SELECT * FROM (Q) alias` and the `TOP`/`LIMIT 0` metadata probes; document it, and test it.

`SQLPrepare` cannot get metadata from 4D before execution. `SQLNumResultCols` and `SQLDescribeCol` between prepare and execute run the statement once with `LIMIT 0` if it is a plain SELECT without parameters; otherwise they return `HY010`. `LIMIT 0` returns full metadata (verified), except after `FOR UPDATE`.

Auto-commit is on by default. Off: a transaction starts with the first statement; `SQLEndTran` ends it. As a failed statement may end 4D's transaction silently (A.3), each statement runs in a nested transaction when there is something to lose. `StatementRollback=0` saves the two round trips; then the driver rolls everything back after any failed statement, and everything but `SQLEndTran` fails with `25S03`, and so does a commit. A transaction started by the application's own `START TRANSACTION` gets the same care in either mode, and `SQLEndTran` ends it (not on Windows in auto-commit mode: there the driver manager returns success without calling the driver). In one that the application nested itself a surplus `COMMIT` would end the outer one, so an error undoes all of them and `25S03` follows until each is ended. In auto-commit mode `UPDATE`, `DELETE`, `INSERT … SELECT` and `INSERT … VALUES` with several rows run in a transaction of their own (A.3). `SQL_TXN_ISOLATION_OPTION` lists what 4D does and nothing more.

## 7. Catalogue

All from `_USER_*`. Search patterns with `%`, `_` and `\` escapes; `SQL_ATTR_METADATA_ID`; schema and catalogue are NULL. Results have exactly the columns, order and types of the ODBC specification. `SQLTables` with the enumeration special cases. `SQLProcedures` returns an empty result.

## 8. Installation

- **macOS**: a signed and notarised `.pkg` that puts the driver in `/Library/ODBC/fourd-odbc/` and registers it with iODBC and unixODBC through their own files, keeping other entries; an uninstall script.
- **Linux**: `.tar.gz` with `odbcinst` template, plus `.deb` and `.rpm` made with nfpm.
- **Windows**: a `.zip` with the signed DLL and `install.ps1`, which uses `SQLInstallDriverExW`. `ConfigDSNW` works without a window.

## 9. Tests

Replay and live suites in C against the driver directly (no manager), then through unixODBC and iODBC. Real clients in CI: `isql`, `iusql`, `pyodbc`, R `odbc`. `DBItest` needs a real 4D and was run by hand for information: most of what fails is `SELECT` without `FROM`, `UNION` and type names that 4D does not parse. By hand, reported as done or not done: Excel for Mac, LibreOffice Base, Excel on Windows, Power BI Desktop.

## 10. Milestones

1. Handles, connection, diagnostics, direct execution, fetch of all types; `isql` works on macOS and Linux.
2. Parameters, conversions, SQLGetData in pieces, transactions.
3. Catalogue, SQLGetInfo, escapes, quoting; `pyodbc` and R pass.
4. Windows, packages, signing workflow, documentation, 0.1.0.

Accepted when: section 9 passes on all five platforms; `pyodbc` reads and writes every type; an invalid handle or a dropped connection never crashes the host.

---

# Appendix A. Rules shared by all SQLlib_4D siblings

## A.1 Foundation

- Built on [SQLlib_4D](https://github.com/miyako/SQLlib_4D) (`lib4d_sql`, C, multi-licensed, used under BSD), as a git submodule at `third_party/SQLlib_4D`, pinned to a release tag. Now **v2.0.2**. Nothing in the submodule is edited here; defects go upstream.
- `FOURD_OPTIONS` (host, TLS, page size, protocol version) and the public `FOURD_API` functions in `lib4d_sql/fourd.h` are the only interface used, wherever that is enough. Where it is not, isolate the use of internals in one file and list it in the README's developer section.
- The library is linked statically into the binary. Only the entry points the host needs are exported (macOS `-exported_symbol`, Linux version script, Windows `.def`), so that names never clash with other modules in the process.
- A connection is not thread safe. The binding serialises calls on one connection, and never holds a runtime-wide lock (GIL and the like) while waiting for the network.
- New code is written from scratch under the MIT licence, "Copyright (c) 2026 Keisuke Miyako". Code is not copied from other drivers. `THIRD_PARTY_NOTICES.md` covers SQLlib_4D and, in binaries, OpenSSL.
- [PDO_4D](https://github.com/miyako/PDO_4D) (MIT, same owner) is the reference implementation for behaviour, tests, build scripts and release workflow. Read it first; its solutions may be reused.

## A.2 Connection settings, the same in every sibling

| Setting | Default | Meaning |
| --- | --- | --- |
| host, port | `localhost`, `19812` | |
| user, password | | |
| connect timeout | 30 s | Covers TCP, TLS and LOGIN |
| read timeout | 0 = none | Longest wait for one answer |
| page size | 100 | Rows per FETCH-RESULT |
| image types | empty | Formats wanted for pictures; empty = as stored |
| sslmode | `disabled` | `disabled`, `preferred`, `required`, `verify_ca`, `verify_full` |
| ssl ca / cert / key / hostname | | PEM paths; name expected in the certificate |

The documentation states plainly that password and data travel unencrypted unless `sslmode` says otherwise, and that only `verify_full` proves the server's identity. Secrets never appear in error messages, logs, or a connection's printed form.

## A.3 What is known about 4D

From PDO_4D (tested against 4D 21.2) and tabularis-4d. Confirm each point against the live fixture when the project first depends on it, and correct this file where 4D disagrees.

**SQL**

- Identifiers are quoted with brackets: `[order date]`. Double quotes and backticks are errors. Strings use single quotes, doubled inside; a backslash is an ordinary character.
- Column names come back in capitals, unless `*` or an alias is used: `SELECT name AS [name]`.
- `SELECT … LIMIT n OFFSET m` works. Derived tables (`FROM (SELECT …)`) cannot be parsed. Joins, subqueries in predicates, views and `CAST` exist. Probe anything else before relying on it, and record the result in the repository.
- Placeholders are `?`. A scanner that rewrites named ones has to skip strings, `[names]`, `--` and `/* */` comments.
- One statement per request. No generated-key retrieval: there is no equivalent of last insert id.
- `COUNT(*)` can be NULL instead of 0 when nothing matches.
- Transactions: `START TRANSACTION`, `COMMIT TRANSACTION`, `ROLLBACK TRANSACTION`; they nest. Isolation is read committed and cannot be chosen. DDL is not rolled back.
- **A statement that fails can end the innermost transaction without a word, or leave it open.** If it ended, what follows is committed at once and a later `ROLLBACK` does nothing. Measured on 21.2 with nested transactions: it stays open after 1301 (syntax, unknown function), 1110, 1058 and an error in a row; it is ended after 1101, 1102, 1108, 1132, 1136, 1193, 1204, 1205, 1248 and after 1113 in a `WHERE` or `UPDATE`. The number does not decide it (1113 does both) and there is no way to ask, so **never guess**: a `COMMIT` or `ROLLBACK` too many is harmless, one too few leaves the outer transaction open and its rows are lost (or stored after a rollback). The driver counts each failed statement's nested transaction and sends that many more at the end; after an error outside a nested one it sends `ROLLBACK` at once. A lost connection rolls back.
- **Outside a transaction a statement that fails halfway keeps the rows it had already changed**: `UPDATE t SET v = 100 / n` reports 1113 at the first `n = 0`, and the rows before it are stored. So do `INSERT … SELECT` and `INSERT … VALUES (…), (…)` with a duplicate key. `START TRANSACTION` before and `ROLLBACK TRANSACTION` after the error undo it, also in a table that never had a record. (4D's setting "SQL Autocommit", off by default, cures only this.)
- After an insert that failed for a duplicate key and was rolled back, 4D 21.2 can refuse that key (1248) even once the row is deleted, on every connection (reproduced with `START`, the duplicate, `ROLLBACK`, `DELETE`, `INSERT`). Without the rollback it does not happen.
- `INSERT … SELECT` whose selected expression fails, as `100 / n` with `n = 0`, crashes the 4D 21.2 server (found by a sibling project).
- A server has one database; there is no `USE`.
- If the first record a table ever had is read inside the transaction that added it, and then rolled back, 4D cannot read the table (error 1220) until another record is added (21.2, 21.3 LTS, 21 R5). Without the read it is fine.
- A `UNIQUE` column in a table without a primary key rejects every insert with 1248; `PRIMARY KEY` works.
- DDL locks the schema: parallel DDL fails with 1208 or 1167.
- Not parsed: `UNION`, `TOP`, `SELECT` without `FROM`, `T.*`, `NATURAL JOIN`, `!=`, `||`, `+` on text, `ORDER BY` an alias or expression, `SELECT NULL`, `{fn}`, `{t}`, `{escape}`, `SAVEPOINT`.
- `CREATE TABLE` knows `INT`, `INT16`, `SMALLINT`, `INT32`, `INT64`, `BIT`, `BOOLEAN`, `REAL`, `FLOAT`, `NUMERIC` (stored as INT64), `TIMESTAMP` (a Date), `INTERVAL` and `DURATION` (a Time), `VARCHAR(n)`, `TEXT`, `CLOB`, `BLOB`, `PICTURE`, `UUID`; not `INTEGER`, `BIGINT`, `DECIMAL`, `CHAR(n)`, `DATE`, `TIME`, `OBJECT`. A foreign key needs `CONSTRAINT name FOREIGN KEY (…) REFERENCES t (…)`.
- An empty Text or BLOB is stored as NULL, an empty Alpha is not.
- An expression that fails in a row after the first page crashes the 4D 21.2 server (found by fourd-dotnet). In the first page it is reported as an error; the connection stays usable (library 2.0.0 lost it).

**Values**

| 4D | Wire type | Notes |
| --- | --- | --- |
| Boolean | `VK_BOOLEAN` | |
| Integer, Long Integer | `VK_BYTE`, `VK_WORD`, `VK_LONG` | |
| Integer 64 bits | `VK_LONG8` | |
| Real | `VK_REAL` | IEEE double; there is no exact decimal |
| Alpha, Text, UUID | `VK_STRING`, `VK_TEXT` | UTF-16LE from the library, with a length in code units |
| Date | `VK_TIME` in the library's naming | Has a time part, normally zero. A zero date (year, month and day 0) is 4D's empty date |
| Time | `VK_DURATION` | Milliseconds; may exceed 24 h |
| BLOB, Picture | `VK_BLOB`, `VK_IMAGE` | Bytes. A picture whose format is not requested arrives as NULL |
| Object | `VK_BLOB_OBJ` | 4D's own binary encoding; `CAST(field AS VARCHAR)` gives JSON |
| (float) | `VK_FLOAT` | Not decoded; report it as unsupported and suggest a CAST |

**Parameters**

- NULL cannot be bound (1110, 1415): it has to be written into the SQL. `= NULL` is a syntax error; 4D has only `IS NULL`.
- 4D does not convert between text and numbers (1108, 1111, 1124). A typed host language sends native types and leaves it at that. A driver that receives everything as text retries with the other type, as PDO_4D does.
- `IMAGE` and object values cannot be bound. Dates are bound as text (`2024-02-29`, with ` 08:30:00.123` if needed), times as `VK_DURATION`, which also works over 24 hours. A Boolean in a condition needs `VK_BOOLEAN`.

**Catalogue**

- `_USER_TABLES(TABLE_NAME, TEMPORARY, …)`, `_USER_VIEWS(VIEW_NAME, …)`
- `_USER_COLUMNS(TABLE_NAME, COLUMN_NAME, DATA_TYPE, DATA_LENGTH, NULLABLE, AUTOINCREMENT, AUTOGENERATE, COLUMN_ID)`; DATA_LENGTH is in bytes, two for each character; NULLABLE is always false for the columns of a view (`_USER_VIEW_COLUMNS`); DATA_TYPE is 1 BOOLEAN, 2 BYTE, 3 SMALLINT, 4 INT, 5 INT64, 6 REAL, 7 FLOAT, 8 DATE, 9 TIME, 10 VARCHAR, 12 PICTURE, 13 UUID, 14 TEXT, 18 BLOB, 21 OBJECT
- `_USER_CONSTRAINTS(CONSTRAINT_ID, CONSTRAINT_NAME, CONSTRAINT_TYPE, TABLE_NAME, RELATED_TABLE_NAME, DELETE_RULE)`; type P primary, R foreign
- `_USER_CONS_COLUMNS(CONSTRAINT_ID, TABLE_NAME, COLUMN_NAME, COLUMN_POSITION, RELATED_COLUMN_NAME)`
- `_USER_INDEXES(INDEX_ID, INDEX_NAME, TABLE_NAME, UNIQUENESS)`, `_USER_IND_COLUMNS(INDEX_ID, TABLE_NAME, COLUMN_NAME, COLUMN_POSITION)`

**Errors.** The server's text is mostly "Failed to execute statement."; the number tells failures apart. Messages say what the number means. The library's own SQLSTATEs are partly PostgreSQL's; use the standard ones below.

| 4D | SQLSTATE | Meaning |
| --- | --- | --- |
| 1101 / 1102 | 42S02 / 42S22 | No such table / column |
| 1105 | 28000 at login; alias clash (42000) in a statement | |
| 1108, 1111, 1124 | HY004, HY105, HY004 | Incompatible types |
| 1110 | 07002 | Wrong number of parameters |
| 1113 | 22012 | Division by zero |
| 1134 | 23000 | Column does not allow NULL (1248 is also seen) |
| 1206, 1221 | HY000 | Record locked by another transaction |
| 1136 | 42S01 | Table exists |
| 1203 | HYC00 | Not implemented by 4D |
| 1214 | 22003 | Out of range |
| 1248 | 23000 | Duplicate value |
| 1301 | 42000 | Syntax error, often a reserved word that needs brackets |
| none (library −1) | 08001 / 08S01 | Cannot connect / connection lost. After 08S01 the connection is unusable |

## A.4 Tests

- **Replay.** The suite runs without 4D: recorded conversations with a real 4D are played back byte for byte, and the client must send exactly what it sent then. `tests/server.php` and `tests/recordings/` in PDO_4D define the format; port the player to the project's own language. Recording is a documented switch.
- **Live.** A 4D fixture (project, headless server) is copied from PDO_4D's `tests/fixture/`, with this project's own port (see the front page). tool4d has no SQL server; the full application is at `/Applications/4D 21.2/`. Live tests run one at a time.
- Every type both ways, NULL, empty and zero values, non-BMP text, 1 MB BLOBs, results over several pages, several open results, errors of each class, a server that hangs up or never answers, TLS in every mode with a good, a wrong and an expired certificate.
- Native code also runs under ASan and UBSan, and a loop of some thousand queries shows stable memory.

## A.5 Repository, CI and release

- Public repository `miyako/fourd-odbc`, default branch `main`, MIT. Files: `README.md`, `CHANGELOG.md`, `LICENSE`, `THIRD_PARTY_NOTICES.md`, `SPEC.md` (this file, kept true as decisions change), `.github/workflows/`.
- README: what it is in two sentences, a complete example, install, settings, types, what differs in 4D's SQL, errors, limits, developing. Plain words, no claims that a test does not back.
- GitHub Actions pinned by commit SHA, `permissions: contents: read` by default, checkouts without persisted credentials. Pull requests run the replay suite on macOS arm64 and x86_64, Windows x64, Linux x86_64 and arm64.
- macOS arm64 runners are scarce: one job per architecture that builds everything in turn, and older runs of a pull request are cancelled.
- macOS deployment target 13.0; Linux binaries built against glibc 2.28 where the toolchain allows (manylinux_2_28), otherwise the floor is stated.
- **Signing.** Published binaries are signed: macOS with Developer ID, hardened runtime and notarisation; Windows through `miyako/4d-windows-signing`. This needs Apple secrets in the new repository (the same six names as in PDO_4D) and an entry in the signing policy, both of which only the owner can grant. The release workflow is manual, checks for them, and fails before it publishes anything unsigned.
- The version lives in one place. 0.x until the owner calls it 1.0.0.
- Registries (PyPI, NuGet, npm, Maven Central, the DuckDB community repository) need the owner's accounts. The workflow is prepared; publishing there is the owner's step.
