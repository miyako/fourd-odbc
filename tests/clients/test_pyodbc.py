"""fourd-odbc with pyodbc: every type both ways, transactions, catalogue.

    FOURD_ODBC_DRIVER=path/to/libfourdodbc.so play tests/recordings/pyodbc.txt python tests/clients/test_pyodbc.py

Without "play", FOURD_PORT names a 4D that runs tests/fixture.
"""
import datetime
import decimal
import os
import uuid

import pyodbc

pyodbc.pooling = False
driver = os.environ["FOURD_ODBC_DRIVER"]
settings = f"Driver={{{driver}}};Server=127.0.0.1;Port={os.environ['FOURD_PORT']};UID=Administrator;"


def check(got, expected):
    assert got == expected, f"{got!r} instead of {expected!r}"


def fails(error, state, function, *arguments):
    try:
        function(*arguments)
    except error as e:
        check(e.args[0], state)
    else:
        raise AssertionError(f"{arguments} did not fail")


connection = pyodbc.connect(settings, autocommit=True)
cursor = connection.cursor()
check(connection.getinfo(pyodbc.SQL_DBMS_NAME), "4D")
cursor.execute("DROP TABLE IF EXISTS py_types")
cursor.execute(
    "CREATE TABLE py_types (id INT32 NOT NULL, b BOOLEAN, s INT16, l INT32, q INT64, r REAL, d TIMESTAMP,"
    " t INTERVAL, v VARCHAR(80), x CLOB, y BLOB, u UUID, PRIMARY KEY (id))"
)

unique = uuid.UUID("01234567-89ab-cdef-0123-456789abcdef")
values = {
    "b": [True, False],
    "s": [-32768, 32767],
    "l": [-2147483648, 2147483647],
    "q": [-(2**63) + 1, 2**63 - 1],
    "r": [0.1, -1e300, 5],
    "d": [datetime.date(2024, 2, 29), datetime.date(1899, 12, 31)],
    "t": [datetime.time(8, 30, 5), datetime.time(23, 59, 59)],
    "v": ["Grüße 😀 日本", "it's", ""],
    "x": ["line 1\nline 2" + "é" * 5000],
    "y": [bytes(range(256)) * 20],
}
number = 0
for column, items in values.items():
    for value in items + [None]:
        number += 1
        cursor.execute(f"INSERT INTO py_types (id, {column}) VALUES (?, ?)", number, value)
        check(cursor.rowcount, 1)
        got = cursor.execute(f"SELECT {column} FROM py_types WHERE id = ?", number).fetchval()
        check(got, value)
        if value is not None:
            check(type(got), float if column == "r" else type(value))

cursor.execute("INSERT INTO py_types (id, u, r) VALUES (100, ?, ?)", unique, decimal.Decimal("-123.45"))
check(tuple(cursor.execute("SELECT u, r FROM py_types WHERE id = 100").fetchone()), (unique.hex.upper(), -123.45))
cursor.execute("INSERT INTO py_types (id, d) VALUES (101, ?)", datetime.datetime(2024, 2, 29, 8, 30, 5, 120000))
check(cursor.execute("SELECT CAST(d AS VARCHAR) FROM py_types WHERE id = 101").fetchval() != "", True)

# 4D keeps an empty Text or BLOB as NULL, but not an empty Alpha
cursor.execute("INSERT INTO py_types (id, v, x, y) VALUES (102, ?, ?, ?)", "", "", b"")
check(tuple(cursor.execute("SELECT v, x, y FROM py_types WHERE id = 102").fetchone()), ("", None, None))

# the description, for a data frame
cursor.execute("SELECT * FROM py_types WHERE id = 1")
check([c[0] for c in cursor.description], ["id", "b", "s", "l", "q", "r", "d", "t", "v", "x", "y", "u"])
check(cursor.description[8][3], 80)
check(cursor.description[1][1], bool)
check(cursor.description[6][1], datetime.date)
cursor.fetchall()

# many rows, both ways of sending them
for fast in (False, True):
    cursor.execute("DELETE FROM py_types WHERE id > 1000")
    cursor.fast_executemany = fast
    cursor.executemany("INSERT INTO py_types (id, v, d) VALUES (?, ?, ?)",
                       [(1001 + i, f"row {i}", datetime.date(2024, 1, 1 + i)) for i in range(20)])
    rows = cursor.execute("SELECT id, v, d FROM py_types WHERE id > 1000 ORDER BY id").fetchall()
    check(len(rows), 20)
    check(tuple(rows[19]), (1020, "row 19", datetime.date(2024, 1, 20)))
cursor.fast_executemany = False

# errors
fails(pyodbc.ProgrammingError, "42S02", cursor.execute, "SELECT x FROM no_such_table")
fails(pyodbc.ProgrammingError, "42000", cursor.execute, "SELEC 1")
fails(pyodbc.IntegrityError, "23000", cursor.execute, "INSERT INTO py_types (id) VALUES (1)")

# transactions, with an error in the middle
connection.autocommit = False
cursor.execute("INSERT INTO py_types (id) VALUES (200)")
fails(pyodbc.IntegrityError, "23000", cursor.execute, "INSERT INTO py_types (id) VALUES (200)")
cursor.execute("INSERT INTO py_types (id) VALUES (201)")
connection.rollback()
check(cursor.execute("SELECT id FROM py_types WHERE id >= 200 AND id < 300").fetchall(), [])
cursor.execute("INSERT INTO py_types (id) VALUES (202)")
connection.commit()
check(cursor.execute("SELECT id FROM py_types WHERE id >= 200 AND id < 300").fetchval(), 202)
connection.rollback()
connection.autocommit = True

# catalogue
check([row.table_name for row in cursor.tables(table="py%")], ["py_types"])
check([row.column_name for row in cursor.columns(table="py_types")][:3], ["id", "b", "s"])
check([row.column_name for row in cursor.primaryKeys("py_types")], ["id"])
check(len(cursor.getTypeInfo().fetchall()), 13)

cursor.execute("DROP TABLE py_types")
connection.close()
print("pyodbc", pyodbc.version, "ok")
