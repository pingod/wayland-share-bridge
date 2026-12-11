/* SPDX-License-Identifier: EUPL-1.2 */
#ifndef DBUS_UTIL_H
#define DBUS_UTIL_H

#include <stdint.h>

#include <dbus/dbus.h>

/*
 * Builders for a{sv} entries shared by the portal client and the tray.  Every
 * string is sanitised to valid UTF-8 first: libdbus aborts the whole process
 * when it is handed an invalid string property.
 */
void append_dict_entry_string(DBusMessageIter *dict, const char *key, const char *value);
void append_dict_entry_bool(DBusMessageIter *dict, const char *key, int value);
void append_dict_entry_int(DBusMessageIter *dict, const char *key, int value);
void append_dict_entry_uint(DBusMessageIter *dict, const char *key, uint32_t value);

#endif /* DBUS_UTIL_H */
