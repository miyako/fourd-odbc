/*
 * fourd-odbc - data sources in the Windows registry, and ConfigDSN.
 *
 * Copyright (c) 2026 Keisuke Miyako
 * SPDX-License-Identifier: MIT
 */
#include "driver.h"
#include "profile.h"

#include <odbcinst.h>

static wchar_t *wide(const char *text)
{
	return units_from_utf8(text, strlen(text), 2, NULL, NULL);
}

char *profile_read(const char *dsn, const char *key)
{
	wchar_t value[1024] = L"";
	wchar_t *section = wide(dsn), *entry = wide(key);
	int n = section && entry ? SQLGetPrivateProfileStringW(section, entry, L"", value, 1024, L"ODBC.INI") : 0;

	free(section);
	free(entry);
	return n > 0 ? utf8_from_units(value, wcslen(value), 2, NULL) : NULL;
}

/* Called by the ODBC administrator, installers and "odbcconf". There is no
 * window: the attributes say it all, as in
 * DSN=Sales\0Server=10.0.0.5\0UID=report\0 */
__declspec(dllexport) BOOL INSTAPI ConfigDSNW(HWND window, WORD request, LPCWSTR driver, LPCWSTR attributes)
{
	const wchar_t *p, *dsn = NULL;
	BOOL ok = TRUE;

	(void)window;
	for (p = attributes; p && *p; p += wcslen(p) + 1) {
		if (_wcsnicmp(p, L"DSN=", 4) == 0) {
			dsn = p + 4;
		}
	}
	if (!dsn || !SQLValidDSNW(dsn)) {
		SQLPostInstallerErrorW(ODBC_ERROR_INVALID_DSN,
			L"This driver has no set-up window. Give the settings on the command line, for example with "
			L"odbcconf /A {CONFIGDSN \"4D (fourd-odbc)\" \"DSN=name|Server=host|UID=user\"}, or use Add-OdbcDsn in PowerShell.");
		return FALSE;
	}
	if (request == ODBC_REMOVE_DSN) {
		return SQLRemoveDSNFromIniW(dsn);
	}
	if (request != ODBC_ADD_DSN && request != ODBC_CONFIG_DSN) {
		SQLPostInstallerErrorW(ODBC_ERROR_INVALID_REQUEST_TYPE, NULL);
		return FALSE;
	}
	if (request == ODBC_ADD_DSN) {
		ok = SQLWriteDSNToIniW(dsn, driver);
	}
	for (p = attributes; ok && p && *p; p += wcslen(p) + 1) {
		const wchar_t *equals = wcschr(p, L'=');
		wchar_t key[64];

		if (!equals || equals - p >= 64 || p + 4 == dsn) {
			continue;
		}
		wcsncpy_s(key, 64, p, (size_t)(equals - p));
		ok = SQLWritePrivateProfileStringW(dsn, key, equals + 1, L"ODBC.INI");
	}
	return ok;
}
