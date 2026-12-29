# Changelog

## 0.1.0

The first version: connections with and without TLS, all of 4D's types both ways, parameters, transactions, the catalogue
functions, ODBC's escapes, and packages for macOS, Linux and Windows.

Built on SQLlib_4D 2.0.1. An error in a row, such as a division by zero, leaves the connection usable.

In manual commit mode a failed statement undoes itself only, whether 4D ended its transaction for it or not.
