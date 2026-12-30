# fourd-odbc

An ODBC driver for [4D](https://www.4d.com) on macOS, Linux and Windows. It lets Excel, Python, R, BI tools and
anything else that speaks ODBC read and write a 4D database through 4D's own SQL server.

```python
import pyodbc

connection = pyodbc.connect("Driver={4D (fourd-odbc)};Server=10.0.0.5;UID=report;PWD=secret;SSLMode=required")
for row in connection.execute("SELECT * FROM Customers WHERE Country = ?", "Japan"):
    print(row.Name)
```

It is a small C library built on [SQLlib_4D](https://github.com/miyako/SQLlib_4D), and a sibling of
[PDO_4D](https://github.com/miyako/PDO_4D). It is version 0.1: see [Limits](#limits) and [Tested with](#tested-with).

## Install

Packages are on the [releases page](https://github.com/miyako/fourd-odbc/releases). If there is none for you yet,
[build it](#developing).

| | |
| --- | --- |
| macOS 13 or later | Open the `.pkg`. It installs in `/Library/ODBC/fourd-odbc` and registers the driver with iODBC (which Excel uses) and with the unixODBC of Homebrew or MacPorts if there is one. Remove it with `sudo /Library/ODBC/fourd-odbc/uninstall.sh`. |
| Linux, glibc 2.28 or later | Install the `.deb` or `.rpm`, or unpack the `.tar.gz` and run `sudo ./install.sh` (`sudo ./install.sh remove` to remove it). |
| Windows, 64-bit | Unpack the `.zip` and run `powershell -ExecutionPolicy Bypass -File install.ps1` as administrator (with `-Remove` to remove it). |

Other drivers and data sources stay as they are. The driver is called `4D (fourd-odbc)`.

In 4D the SQL server has to be started (*Database Settings > SQL*, or `START SQL SERVER`), and the user needs access to it.

## Data sources

A connection string can say everything. To keep the settings under a name instead, put them in `~/.odbc.ini` on Linux and
macOS (for iODBC also `~/Library/ODBC/odbc.ini`):

```ini
[Sales]
Driver = 4D (fourd-odbc)
Server = 10.0.0.5
UID = report
SSLMode = required
```

The driver has no window. On Windows use PowerShell, not the *Add* button of the ODBC administrator:

```powershell
Add-OdbcDsn -Name Sales -DriverName "4D (fourd-odbc)" -DsnType User -SetPropertyValue "Server=10.0.0.5", "SSLMode=required"
```

Windows does not let `UID` and `PWD` be stored this way; the program asks for them or has them in its connection string.

## Settings

| Key | Default | |
| --- | --- | --- |
| `Server`, `Port` | `localhost`, 19812 | |
| `UID`, `PWD` | | 4D user and password |
| `SSLMode` | `disabled` | `disabled`, `preferred`, `required`, `verify_ca`, `verify_full` |
| `SSLCA` | the system's | PEM file with the authorities to trust. Required for the `verify_` modes on Windows |
| `SSLCert`, `SSLKey` | | Client certificate |
| `SSLHostname` | `Server` | The name the certificate must have |
| `ConnectTimeout` | 30 | Seconds |
| `ReadTimeout` | 0 (none) | Seconds without an answer after which the connection is given up |
| `PageSize` | 100 | Rows fetched at a time |
| `ObjectsAsJSON` | 0 | 1 reads Object fields as JSON text instead of 4D's binary format |
| `StatementRollback` | 1 | See [Transactions](#transactions) |
| `TranslateQuotes` | 1 | Turns `"name"` into 4D's `[name]` |
| `MaxVarchar` | 4000 | Length reported for text whose real limit is unknown |
| `ImageTypes` | | Picture formats to ask 4D for, such as `png jpg` |

**Encryption.** With `SSLMode=disabled`, the default, the password and all data cross the network unencrypted. `preferred`
falls back to that if TLS fails. `required` encrypts but does not check who answers. `verify_ca` checks the certificate
but not its name. Only `verify_full` proves that you talk to your own server.

## Types

| 4D | ODBC | |
| --- | --- | --- |
| Boolean | `SQL_BIT` | |
| Integer, Long Integer, Integer 64 bits | `SQL_SMALLINT`, `SQL_INTEGER`, `SQL_BIGINT` | |
| Real | `SQL_DOUBLE` | 4D has no exact decimals |
| Date | `SQL_TYPE_DATE` | `!00-00-00!` is NULL. Created as `TIMESTAMP` |
| Time | `SQL_TYPE_TIME` | Created as `INTERVAL`. Negative times and those over 24 hours do not fit in ODBC's structure; read them as text |
| Alpha | `SQL_WVARCHAR` | |
| Text | `SQL_WLONGVARCHAR` | 4D stores an empty Text as NULL |
| BLOB, Picture | `SQL_LONGVARBINARY` | 4D stores an empty BLOB as NULL |
| UUID | `SQL_WVARCHAR(32)` | 32 hexadecimal digits; can be fetched as `SQL_C_GUID` |
| Object | `SQL_LONGVARBINARY` | JSON with `ObjectsAsJSON=1`. Cannot be written with SQL |

Text is Unicode throughout, including characters outside the Basic Multilingual Plane. Programs that ask for `SQL_C_CHAR`
get UTF-8 on macOS and Linux, and the ANSI code page on Windows.

## What differs in 4D's SQL

The driver passes SQL on, after translating ODBC's escapes (`{d '…'}`, `{t '…'}`, `{ts '…'}`, `{fn …}`, `{oj …}`,
`{escape …}`), `"quoted names"`, `SELECT TOP n`, and the simple `SELECT * FROM (query) alias` that BI tools wrap around
queries. 4D itself:

- has no `UNION`, no subquery in `FROM`, no `SELECT` without `FROM`, no `T.*`, no `||`, no `!=` and no `ORDER BY` of an
  alias or expression;
- returns the names of selected columns in capitals (`SELECT id` gives `ID`), and as they were created for `SELECT *`; an alias is kept as it is written: `SELECT id AS "id"`;
- does not accept a NULL parameter in a comparison (`WHERE x = ?`); use `IS NULL`;
- does not convert between text and numbers. If a program sends a number as text, the driver tries once more with the
  number.

### Transactions

When a statement fails, 4D may silently end the transaction, depending on the error: what came before is undone, and
**what comes after is committed at once**, whatever you do later. The driver therefore puts each statement of a
transaction into a nested one of its own, so that an error undoes that statement only. This costs two more round trips
for each statement. With `StatementRollback=0` they are saved, and after any error the driver rolls everything back and
refuses every statement with SQLSTATE `25S03` until you end the transaction.

It makes no difference whether the transaction comes from manual commit mode or from your own `START TRANSACTION`:

- `SQLEndTran` ends those started in SQL as well, all of them. If you switch to manual commit while one is open, it goes
  on as the transaction of that mode; switching back commits it. On Windows the driver manager keeps `SQLEndTran` to itself in auto-commit mode and
  reports success, so there end with `COMMIT TRANSACTION` or `ROLLBACK TRANSACTION` in SQL what you started in SQL.
- You can nest transactions with `START TRANSACTION`. There the driver cannot protect single statements: an error undoes
  **all** of them if anything was changed, and everything fails with `25S03` until you call `SQLEndTran` or have sent a
  `ROLLBACK TRANSACTION` for each `START TRANSACTION`.
- What is still open when you disconnect is rolled back.

Outside of a transaction, 4D keeps the rows that a statement had changed before it failed. The driver puts `UPDATE`,
`DELETE`, `INSERT … SELECT` and `INSERT` with several rows into a transaction of their own, so that they change all rows or
none, also with `StatementRollback=0`. This costs two more round trips. An `INSERT` of one row is sent as it is. With an
array of parameters each set is a statement of its own; those that succeeded stay.

4D 21.2 has a fault to know about: if an insert fails because of a duplicate key and is rolled back, 4D can go on refusing
that key as a duplicate (error 1248) even when the row that had it is deleted, for all connections. This can happen after
an error in a transaction, and with an `INSERT` of several rows.

`CREATE`, `DROP` and `ALTER` are not undone by a rollback. The isolation level is read committed.

## Errors

4D's error number is the native error code, and the message says what it means. The usual SQLSTATEs: `28000` wrong user or
password, `08001` cannot connect, `08S01` connection lost (it stays unusable), `42S02` and `42S22` no such table or column,
`42000` syntax error, `23000` duplicate or NULL in a column that does not allow it, `HYC00` not supported.

## Limits

- Forward-only cursors; no bookmarks, no asynchronous calls, no `SQLBulkOperations`, no output parameters.
- One statement at a time in `SQLExecDirect`.
- A connection must not be used by two threads at once; the driver makes them wait for each other.
- `SQLDescribeParam` is not available, as 4D does not describe parameters.
- `SQL_ATTR_QUERY_TIMEOUT` is not supported; `ReadTimeout` ends the connection instead.
- 4D 21.2 crashes if an expression fails (such as `6 / id` with a zero) in a row after the first page. No client can
  prevent this, other than with a `PageSize` larger than the result.
- No 32-bit build and none for Windows on ARM.

## Tested with

Automatically, against recorded conversations with 4D 21.2, on macOS (arm64, x86_64), Linux (x86_64, arm64) and Windows x64:
the driver on its own; through unixODBC, iODBC (macOS) and the driver manager of Windows; `isql` and `iusql`; `pyodbc`; R's
`odbc` (Linux).

Not tested yet: Excel, LibreOffice Base, Power BI. Reports are welcome.

## Developing

```sh
git clone --recursive https://github.com/miyako/fourd-odbc
cd fourd-odbc
cmake -S . -B build            # needs OpenSSL, and unixODBC's headers except on Windows
cmake --build build
ctest --test-dir build
```

The tests play back recorded conversations and need no 4D; the driver has to send exactly what it sent then. To run them
against a real 4D, or to record them again, start the test database (4D for macOS is needed) and name it:

```sh
tests/fixture/serve.sh &
build/tests/test_driver --live 127.0.0.1:19831
build/tests/test_driver --record 127.0.0.1:19831 types
build/tests/play --record 127.0.0.1:19831 tests/recordings/pyodbc.txt python tests/clients/test_pyodbc.py
build/tests/test_driver --live 127.0.0.1:19831 --loop 10000     # for a look at the memory
```

`-DUNIXODBC_DIR=prefix` and `-DIODBC_DIR=prefix` build the suite for the driver managers too, `-DFOURD_ODBC_SANITIZE=ON`
builds with ASan and UBSan.

[SPEC.md](SPEC.md) explains the design and what was found out about 4D. All use of SQLlib_4D's internals (its headers
`fourd_int.h` and the functions behind connecting, sending and reading) is in `src/wire.c`; look there when the library is updated.

## Licence

[MIT](LICENSE). [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) covers SQLlib_4D and OpenSSL, which are part of the binaries.
Not a product of 4D SAS.
