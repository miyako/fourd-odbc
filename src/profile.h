/* fourd-odbc - data sources. Copyright (c) 2026 Keisuke Miyako. SPDX-License-Identifier: MIT */
#ifndef FOURD_ODBC_PROFILE_H
#define FOURD_ODBC_PROFILE_H

/* One key of a data source, UTF-8, to be freed; NULL if there is none. */
char *profile_read(const char *dsn, const char *key);

#endif
