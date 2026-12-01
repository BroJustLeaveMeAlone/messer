/*
 * SQLite for Messer's sqlite module (lib/sqlite.msr).
 *
 * Compiled with SQLite (runtime/vendor/sqlite, the official amalgamation)
 * into build/messer_sqlite.o and build/sqlite3.o, which the compiler links
 * only into programs that use the sqlite module. Loading it fills
 * msr_sqlite_hook (declared in messer_rt.h), so the runtime itself never
 * refers to SQLite.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sqlite3.h"

/* the same struct as in messer_rt.h (keep them in step) */
typedef struct msr_sqlite_api {
    void *(*open)(const char *path, char *err, size_t errn);
    void (*close)(void *db);
    int (*exec)(void *db, const char *sql, char *err, size_t errn);
    void *(*prepare)(void *db, const char *sql, int n, char *err, size_t errn);
    int (*bind_null)(void *st, int i);
    int (*bind_int)(void *st, int i, int64_t v);
    int (*bind_float)(void *st, int i, double v);
    int (*bind_text)(void *st, int i, const char *s, int n);
    int (*bind_blob)(void *st, int i, const char *s, int n);
    int (*bind_count)(void *st);
    int (*step)(void *st); /* 1: a row, 0: done, -1: an error (errmsg) */
    int (*columns)(void *st);
    const char *(*column_name)(void *st, int i);
    int (*column_type)(void *st, int i); /* 0 null, 1 integer, 2 real, 3 text, 4 blob */
    int64_t (*column_int)(void *st, int i);
    double (*column_float)(void *st, int i);
    const char *(*column_bytes)(void *st, int i, int *n); /* text or blob */
    void (*finalize)(void *st);
    const char *(*errmsg)(void *db);
    int64_t (*last_id)(void *db);
    int64_t (*changes)(void *db);
} msr_sqlite_api;
extern msr_sqlite_api *msr_sqlite_hook;

static void *s_open(const char *path, char *err, size_t errn) {
    sqlite3 *db = NULL;
    int rc = sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_URI | SQLITE_OPEN_FULLMUTEX, NULL);
    if (rc != SQLITE_OK) {
        snprintf(err, errn, "can't open the database %s: %s", path, db ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
        sqlite3_close(db);
        return NULL;
    }
    sqlite3_busy_timeout(db, 5000); /* another program writing: wait up to 5 s */
    sqlite3_extended_result_codes(db, 1);
    return db;
}
static void s_close(void *db) { sqlite3_close_v2((sqlite3 *)db); }
static int s_exec(void *db, const char *sql, char *err, size_t errn) {
    char *msg = NULL;
    int rc = sqlite3_exec((sqlite3 *)db, sql, NULL, NULL, &msg);
    if (rc != SQLITE_OK) {
        snprintf(err, errn, "%s", msg ? msg : sqlite3_errstr(rc));
        sqlite3_free(msg);
        return -1;
    }
    return 0;
}
static void *s_prepare(void *db, const char *sql, int n, char *err, size_t errn) {
    sqlite3_stmt *st = NULL;
    const char *tail = NULL;
    int rc = sqlite3_prepare_v2((sqlite3 *)db, sql, n, &st, &tail);
    if (rc != SQLITE_OK) {
        snprintf(err, errn, "%s", sqlite3_errmsg((sqlite3 *)db));
        return NULL;
    }
    if (!st) {
        snprintf(err, errn, "there's no SQL statement in this text");
        return NULL;
    }
    while (tail && *tail && (*tail == ' ' || *tail == '\t' || *tail == '\n' || *tail == '\r' || *tail == ';')) tail++;
    if (tail && *tail) { /* one statement at a time here: several go through exec */
        sqlite3_finalize(st);
        snprintf(err, errn, "only one SQL statement at a time (several, without ? values, go through db.exec)");
        return NULL;
    }
    return st;
}
static int s_bind_null(void *st, int i) { return sqlite3_bind_null((sqlite3_stmt *)st, i); }
static int s_bind_int(void *st, int i, int64_t v) { return sqlite3_bind_int64((sqlite3_stmt *)st, i, v); }
static int s_bind_float(void *st, int i, double v) { return sqlite3_bind_double((sqlite3_stmt *)st, i, v); }
static int s_bind_text(void *st, int i, const char *s, int n) { return sqlite3_bind_text((sqlite3_stmt *)st, i, s, n, SQLITE_TRANSIENT); }
static int s_bind_blob(void *st, int i, const char *s, int n) { return sqlite3_bind_blob((sqlite3_stmt *)st, i, s, n, SQLITE_TRANSIENT); }
static int s_bind_count(void *st) { return sqlite3_bind_parameter_count((sqlite3_stmt *)st); }
static int s_step(void *st) {
    int rc = sqlite3_step((sqlite3_stmt *)st);
    return rc == SQLITE_ROW ? 1 : rc == SQLITE_DONE ? 0 : -1;
}
static int s_columns(void *st) { return sqlite3_column_count((sqlite3_stmt *)st); }
static const char *s_column_name(void *st, int i) { return sqlite3_column_name((sqlite3_stmt *)st, i); }
static int s_column_type(void *st, int i) {
    switch (sqlite3_column_type((sqlite3_stmt *)st, i)) {
    case SQLITE_INTEGER: return 1;
    case SQLITE_FLOAT: return 2;
    case SQLITE_TEXT: return 3;
    case SQLITE_BLOB: return 4;
    default: return 0;
    }
}
static int64_t s_column_int(void *st, int i) { return sqlite3_column_int64((sqlite3_stmt *)st, i); }
static double s_column_float(void *st, int i) { return sqlite3_column_double((sqlite3_stmt *)st, i); }
static const char *s_column_bytes(void *st, int i, int *n) {
    sqlite3_stmt *s = (sqlite3_stmt *)st;
    const char *p = sqlite3_column_type(s, i) == SQLITE_BLOB ? (const char *)sqlite3_column_blob(s, i) : (const char *)sqlite3_column_text(s, i);
    *n = sqlite3_column_bytes(s, i);
    return p ? p : "";
}
static void s_finalize(void *st) { sqlite3_finalize((sqlite3_stmt *)st); }
static const char *s_errmsg(void *db) { return sqlite3_errmsg((sqlite3 *)db); }
static int64_t s_last_id(void *db) { return sqlite3_last_insert_rowid((sqlite3 *)db); }
static int64_t s_changes(void *db) { return sqlite3_changes64((sqlite3 *)db); }

static msr_sqlite_api api = {s_open,       s_close,      s_exec,        s_prepare,     s_bind_null,  s_bind_int,     s_bind_float,
                             s_bind_text,  s_bind_blob,  s_bind_count,  s_step,        s_columns,    s_column_name,  s_column_type,
                             s_column_int, s_column_float, s_column_bytes, s_finalize, s_errmsg,     s_last_id,      s_changes};

__attribute__((constructor)) static void messer_sqlite_register(void) { msr_sqlite_hook = &api; }
