# fourd-odbc with R's DBI and odbc.
#   FOURD_ODBC_DRIVER="4D (fourd-odbc)" play tests/recordings/r.txt Rscript tests/clients/test_odbc.R
suppressPackageStartupMessages(library(DBI))

connection <- dbConnect(odbc::odbc(), .connection_string = sprintf(
  "Driver={%s};Server=127.0.0.1;Port=%s;UID=Administrator;", Sys.getenv("FOURD_ODBC_DRIVER"), Sys.getenv("FOURD_PORT")))
invisible(dbExecute(connection, "DROP TABLE IF EXISTS r_types"))
invisible(dbExecute(connection, "CREATE TABLE r_types (id INT32, b BOOLEAN, r REAL, d TIMESTAMP, v VARCHAR(80), x CLOB, y BLOB)"))

insert <- dbSendStatement(connection, "INSERT INTO r_types (id, b, r, d, v, x) VALUES (?, ?, ?, ?, ?, ?)")
dbBind(insert, list(1:3, c(TRUE, FALSE, NA), c(0.5, -1e10, NA), as.Date(c("2024-02-29", "1999-12-31", NA)),
  c("Gr\u00fc\u00dfe \U1F600", "it's", NA), c("a\nb", strrep("x", 10000), NA)))
stopifnot(dbGetRowsAffected(insert) == 3)
dbClearResult(insert)

rows <- dbGetQuery(connection, "SELECT id, b, r, d, v, x, y FROM r_types ORDER BY id")
names(rows) <- tolower(names(rows)) # 4D answers names in capitals, unless one asks for *
str(rows, nchar.max = 40)
stopifnot(
  identical(rows$id, 1:3),
  identical(as.logical(rows$b), c(TRUE, FALSE, NA)),
  identical(rows$r, c(0.5, -1e10, NA)),
  identical(format(rows$d), c("2024-02-29", "1999-12-31", NA)),
  identical(rows$v, c("Gr\u00fc\u00dfe \U1F600", "it's", NA)),
  identical(rows$x, c("a\nb", strrep("x", 10000), NA)))

found <- dbGetQuery(connection, "SELECT v FROM r_types WHERE id = ?", params = list(2L))
stopifnot(identical(found[[1]], "it's"))

dbBegin(connection)
invisible(dbExecute(connection, "DELETE FROM r_types"))
dbRollback(connection)
stopifnot(dbGetQuery(connection, "SELECT COUNT(*) AS n FROM r_types")[[1]] == 3)

message <- tryCatch(dbGetQuery(connection, "SELECT nope FROM r_types"), error = conditionMessage)
stopifnot(grepl("nope|column", message))

invisible(dbExecute(connection, "DROP TABLE r_types"))
dbDisconnect(connection)
cat("R odbc", format(packageVersion("odbc")), "ok\n")
