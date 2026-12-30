# Changelog

## Unreleased

- A transaction started with `START TRANSACTION` in SQL is as safe as one of manual commit mode. After an error 4D could
  silently end it: what followed was stored at once and could not be rolled back.
- In auto-commit mode `UPDATE`, `DELETE`, `INSERT … SELECT` and `INSERT` with several rows change all rows or none. 4D
  keeps those it had changed before the error.

**Changes in behaviour**

- `SQLEndTran` and switching from manual to auto-commit end transactions started in SQL, nested ones included. (On
  Windows the driver manager does not pass `SQLEndTran` on in auto-commit mode; use `COMMIT TRANSACTION` in SQL there.)
  Setting auto-commit when it is on already commits nothing.
- In manual commit mode `COMMIT` and `ROLLBACK` in SQL end one level, no longer all of them, if you nested transactions
  with `START TRANSACTION`.
- An error in a nested transaction undoes the outer ones, too, if anything was changed. Statements, `START` and `COMMIT`
  then fail with `25S03` until all are ended. If it happens in an array of parameters, all sets are reported as failed.
- `COMMIT TRANSACTION` in SQL reports `25S03`, as `SQLEndTran` does, if an error has undone the transaction.
- The statements named above cost two more round trips in auto-commit mode.

## 0.1.0

The first version: connections with and without TLS, all of 4D's types both ways, parameters, transactions, the catalogue
functions, ODBC's escapes, and packages for macOS, Linux and Windows.

Built on SQLlib_4D 2.0.2. An error in a row, such as a division by zero, leaves the connection usable.

In manual commit mode a failed statement undoes itself only, whether 4D ended its transaction for it or not.
