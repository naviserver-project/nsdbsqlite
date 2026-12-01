/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * The Initial Developer of the Original Code and related documentation
 * is America Online, Inc. Portions created by AOL are Copyright (C) 1999
 * America Online, Inc. All Rights Reserved.
 */

/*
 * nsdbsqlite.c --
 *
 *      Implements the nsdb driver interface for the  SQLite database.
 *
 *   Dossy Shiobara <dossy@panoptic.com>
 *   Author Vlad Seryakov <vlad@crystalballinc.com>
 *   Gustaf Neumann <neumann@wu.ac.at>
 *
 */

#include "ns.h"
#include "nsdb.h"
#include "sqlite3.h"
#include <limits.h>
#include <math.h>

#define DRIVER_VERSION "0.9"

/* String literals only; concatenation prevents accidental pointer arguments. */
#define NEW_LITERAL_OBJ(literal) Tcl_NewStringObj("" literal, sizeof("" literal) - 1)


/*
 * Exported variables.
 */

NS_EXPORT int   Ns_ModuleVersion = 1;
NS_EXPORT NsDb_DriverInitProc Ns_DbDriverInit;

static Ns_LogSeverity SqliteScanDebugSeverity;

#if defined(NS_MODULE_INFO_VERSION) && defined(NS_MODULE_TAG)
NS_EXPORT Ns_ModuleInfoProc Ns_ModuleGetInfo;
/* Provide module build and ABI information for runtime introspection. */
NS_EXPORT void
Ns_ModuleGetInfo(Ns_ModuleInfo *infoPtr)
{
    Ns_ModuleInfoInit(infoPtr, NS_MODULE_INFO_VERSION,
                      NS_MODULE_NAME,
                      DRIVER_VERSION,
                      NS_MODULE_TAG,
                      "db-driver",
                      1u);
}
#endif

typedef struct {
    sqlite3       *db;
    sqlite3_int64  nrows;
    sqlite3_int64  affected;
    bool           statementScanStatus;
} Connection;

typedef struct {
    unsigned long   ncolumns;
    sqlite3_int64   totalBefore;
    sqlite3_stmt   *stmt;
    bool            spPending;
    bool            scanStatus;
    bool            scanStatusLogged;
    Ns_Time         scanStartedAt;
} Context;

/*
 * Pool policies are optional. Without a configured value, SQLite retains its
 * native default or persistent journal mode. Policies apply only to main;
 * applications own the policy of any databases they explicitly attach.
 */
typedef enum {
    PolicyBusyTimeout, PolicyJournal, PolicySynchronous, PolicyWalCheckpoint,
    PolicyCache, PolicyTempStore, PolicyMmap, PolicyJournalLimit, PolicyCount
} PolicyIndex;

typedef struct {
    const char        *key;
    const char        *pragma;
    const char *const *names;
    sqlite3_int64      minimum;
    sqlite3_int64      maximum;
} PolicySpec;

typedef struct {
    bool           configured[PolicyCount];
    sqlite3_int64  values[PolicyCount];
    bool           statementScanStatus;
} PoolPolicy;

static const char *const journalNames[] = {"DELETE", "TRUNCATE", "PERSIST", "MEMORY", "WAL", "OFF", NULL};
static const char *const synchronousNames[] = {"OFF", "NORMAL", "FULL", "EXTRA", NULL};
static const char *const tempNames[] = {"DEFAULT", "FILE", "MEMORY", NULL};
static const PolicySpec policySpecs[PolicyCount] = {
    {"busyTimeoutMs",          "busy_timeout",       NULL,               0, INT_MAX},
    {"journalMode",            "journal_mode",       journalNames,       0, 0},
    {"synchronous",            "synchronous",        synchronousNames,   0, 0},
    {"walAutoCheckpointPages", "wal_autocheckpoint",  NULL,               0, INT_MAX},
    {"cacheSizeKiB",           "cache_size",         NULL,               1, INT_MAX},
    {"tempStore",              "temp_store",         tempNames,          0, 0},
    {"mmapSizeBytes",          "mmap_size",          NULL,               0, INT64_MAX},
    {"journalSizeLimitBytes",  "journal_size_limit", NULL,              -1, INT64_MAX}
};

static Ns_ReturnCode DbPoolPolicyRead(const char *pool, PoolPolicy *policy)
    NS_GNUC_NONNULL(2);
static int DbPoolPolicyValue(sqlite3 *db, PolicyIndex index, sqlite3_int64 *value)
    NS_GNUC_NONNULL(1, 3);
static Ns_ReturnCode DbPoolPolicyApply(Ns_DbHandle *handle, const PoolPolicy *policy)
    NS_GNUC_NONNULL(1, 2);


/*
 * Local functions defined in this file.
 */

static Ns_ReturnCode DbConfigureDatasources(const char *driver);
static Ns_Set *DbBindRow(Ns_DbHandle *handle);
static void DbError(Ns_DbHandle *handle, const char *operation);
static Ns_ReturnCode DbCancel(Ns_DbHandle *handle);
#ifdef SQLITE_ENABLE_STMT_SCANSTATUS
static void DbScanStatusLog(Ns_DbHandle *handle, Context *contextPtr);
#endif
static int DbClose(Ns_DbHandle *handle);
static int DbExec(Ns_DbHandle *handle, char *sql);
static Ns_ReturnCode DbPrepare(Ns_DbHandle *handle, const char *sql);
static bool DbSqlTailIsEmpty(const char *tail);
static int DbExecutePrepared(Ns_DbHandle *handle);
static int DbFlush(Ns_DbHandle *handle);
static Ns_ReturnCode DbResetHandle(Ns_DbHandle *handle);
static int DbGetRow(Ns_DbHandle *handle, Ns_Set *row);
static int DbGetRowCount(Ns_DbHandle *handle);
static const char *DbName(void);
static Ns_ReturnCode DbOpen(Ns_DbHandle *handle);
static Ns_ReturnCode DbServerInit(char *server, char *module, char *driver);
static int DbSpExec(Ns_DbHandle *handle);
static Ns_ReturnCode DbSpStart(Ns_DbHandle *handle, char *procname);
static const char *DbType(Ns_DbHandle *handle);
#if NS_VERSION_NUM >= 50000
static Tcl_Obj *DbVersionInfo(Ns_DbHandle *handle);
#endif

static Ns_TclTraceProc DbInterpInit;
static TCL_OBJCMDPROC_T DbObjCmd;
#ifdef NS_DB_STATS_ABI
static Ns_DbStatsProc DbStats NS_GNUC_NONNULL(1, 2);
#endif
static int DbStatsCollect(Tcl_Interp *interp, Ns_DbHandle *handle, const char *database, bool legacy)
    NS_GNUC_NONNULL(1, 2);

#ifdef NS_DB_BATCH_ABI
static Ns_DbBatchDriverProc DbBatchOps;
static Tcl_Obj *BatchCapabilities(void);

static bool                  BatchSupports(const Ns_DbBatchColumn *column) NS_GNUC_NONNULL(1);
static Ns_DbBatchTransaction BatchTransaction(Ns_DbHandle *handle) NS_GNUC_NONNULL(1);
static int  BatchFail(Tcl_Interp *interp, Ns_DbHandle *handle, const char *code, Tcl_WideInt row,
                      const char *column, const char *message) NS_GNUC_NONNULL(1, 2, 3, 6);

static bool BatchInteger(const unsigned char *bytes, size_t length, bool micros,
                         sqlite3_int64 *value) NS_GNUC_NONNULL(1, 4);

static bool BatchTimestamp(const unsigned char *bytes, size_t length, sqlite3_int64 *value)
    NS_GNUC_NONNULL(1, 3);
static void BatchQuote(Tcl_DString *sql, const char *name) NS_GNUC_NONNULL(1, 2);
static int  BatchAffinity(const char *type) NS_GNUC_NONNULL(1);
static int  BatchInsert(Tcl_Interp *interp, Ns_DbHandle *handle, const Ns_DbBatch *batch,
                        Tcl_Obj *table, const Ns_DbBatchMapping *mapping, size_t mapped,
                        Tcl_WideInt *inserted) NS_GNUC_NONNULL(1, 2, 3, 4, 5, 7);

static const Ns_DbBatchDriverOps batchOps = {NS_DB_BATCH_ABI,     sizeof(Ns_DbBatchDriverOps),
                                             "prepared-bindings", BatchSupports,
                                             BatchCapabilities,   BatchTransaction,
                                             BatchInsert};
#endif

#ifdef NS_DB_BIND_ABI
/*
 * Keep one external text encoding in the value's Tcl_Obj.
 * Its string representation remains authoritative. Tcl operations which replace
 * the internal representation discard this cache; duplicates share its bytes.
 * Callers hold a reference until SQLite has copied the bytes. Foreign object
 * types keep their internal representation and use temporary external bytes.
 * Explicit binary bindings never enter this path.
 */
typedef struct BoundText {
    unsigned      refs;
    Tcl_Encoding  encoding;
    Tcl_DString   bytes;
} BoundText;

static void
BoundTextRelease(BoundText *textPtr)
{
    if (--textPtr->refs == 0u) {
        Tcl_DStringFree(&textPtr->bytes);
        Tcl_FreeEncoding(textPtr->encoding);
        ns_free(textPtr);
    }
}

static void
BoundTextFree(Tcl_Obj *objPtr)
{
    BoundTextRelease(objPtr->internalRep.twoPtrValue.ptr1);
}

static void
BoundTextDup(Tcl_Obj *srcPtr, Tcl_Obj *dstPtr)
{
    BoundText *textPtr = srcPtr->internalRep.twoPtrValue.ptr1;

    textPtr->refs++;
    dstPtr->internalRep.twoPtrValue.ptr1 = textPtr;
    dstPtr->internalRep.twoPtrValue.ptr2 = NULL;
    dstPtr->typePtr = srcPtr->typePtr;
}

static CONST86 Tcl_ObjType boundTextType = {
    "nsdbsqlite:bound-text",
    BoundTextFree,
    BoundTextDup,
    NULL,
    NULL
#ifdef TCL_OBJTYPE_V0
   ,TCL_OBJTYPE_V0
#endif
};

static BoundText *
BoundTextGet(Tcl_Interp *interp, Tcl_Obj *objPtr)
{
    Tcl_Encoding  encoding = Tcl_GetEncoding(interp, NULL);
    BoundText    *textPtr;
    TCL_SIZE_T    length;
    const char   *value;

    if (encoding == NULL) {
        return NULL;
    }
    if (objPtr->typePtr == &boundTextType) {
        textPtr = objPtr->internalRep.twoPtrValue.ptr1;
        if (textPtr->encoding == encoding) {
            Tcl_FreeEncoding(encoding);
            textPtr->refs++;
            return textPtr;
        }
    }

    /*
     * Convert and validate before replacing the old representation. Failed
     * conversion leaves the original value and any previous cache intact.
     */
    value = Tcl_GetStringFromObj(objPtr, &length);
    textPtr = ns_calloc(1u, sizeof(BoundText));
    textPtr->refs = 1u;
    textPtr->encoding = encoding;
    Tcl_UtfToExternalDString(encoding, value, length, &textPtr->bytes);
    if (strlen(textPtr->bytes.string) != (size_t)textPtr->bytes.length) {
        BoundTextRelease(textPtr);
        Tcl_SetObjResult(interp, Tcl_NewStringObj("bind value contains NUL character", -1));
        return NULL;
    }

    /*
     * Cache only ordinary strings. Other types can carry state which their
     * string cannot reconstruct: opaque objects, list/dictionary elements,
     * or even a double's NaN payload. Keep those representations intact and
     * return temporary bytes instead of replacing them with this cache.
     */
    if (objPtr->typePtr != NULL && objPtr->typePtr != &boundTextType
        && objPtr->typePtr != Tcl_GetObjType("string")) {
        return textPtr;
    }
    if (objPtr->typePtr != NULL && objPtr->typePtr->freeIntRepProc != NULL) {
        objPtr->typePtr->freeIntRepProc(objPtr);
    }
    objPtr->internalRep.twoPtrValue.ptr1 = textPtr;
    objPtr->internalRep.twoPtrValue.ptr2 = NULL;
    objPtr->typePtr = &boundTextType;
    textPtr->refs++;
    return textPtr;
}

static Ns_DbBindTypedExecProc DbBindExec;
#endif

#ifdef NS_DB_BIND_PARAMETER_ABI
/* Numbered markers avoid SQLite's name searches while preparing large lists. */
static Tcl_Obj *
DbBindParameter(TCL_SIZE_T position)
{
    return Tcl_ObjPrintf("?%" TCL_LL_MODIFIER "d", (Tcl_WideInt)position + 1);
}
#endif

static Ns_DbProc dbProcs[] = {
    { DbFn_ServerInit,   (ns_funcptr_t)DbServerInit },
    { DbFn_Name,         (ns_funcptr_t)DbName },
    { DbFn_DbType,       (ns_funcptr_t)DbType },
    { DbFn_OpenDb,       (ns_funcptr_t)DbOpen },
    { DbFn_CloseDb,      (ns_funcptr_t)DbClose },
    { DbFn_GetRow,       (ns_funcptr_t)DbGetRow },
    { DbFn_GetRowCount,  (ns_funcptr_t)DbGetRowCount },
    { DbFn_Flush,        (ns_funcptr_t)DbFlush },
    { DbFn_Cancel,       (ns_funcptr_t)DbCancel },
    { DbFn_ResetHandle,  (ns_funcptr_t)DbResetHandle },
    { DbFn_Exec,         (ns_funcptr_t)DbExec },
#ifdef NS_DB_BIND_ABI
    { DbFn_BindTyped,    (ns_funcptr_t)DbBindExec },
#endif
#ifdef NS_DB_BIND_PARAMETER_ABI
    { DbFn_BindParameter, (ns_funcptr_t)DbBindParameter },
#endif
#ifdef NS_DB_STATS_ABI
    { DbFn_Stats,        (ns_funcptr_t)DbStats },
#endif
    { DbFn_BindRow,      (ns_funcptr_t)DbBindRow },
    { DbFn_SpStart,      (ns_funcptr_t)DbSpStart },
    { DbFn_SpExec,       (ns_funcptr_t)DbSpExec },
#if NS_VERSION_NUM >= 50000
    { DbFn_Version,     (ns_funcptr_t)DbVersionInfo },
#endif
#ifdef NS_DB_BATCH_ABI
    { DbFn_Batch,       (ns_funcptr_t)DbBatchOps },
#endif
    { 0, NULL }
};

#ifdef NS_DB_BATCH_ABI
/* Optional native batch sink. No commits, fallback SQL text, or Tcl row values. */

/*
 *----------------------------------------------------------------------
 *
 * BatchSupports --
 *
 *      Check support for a JSON base type and its schema refinements.
 *
 * Results:
 *      True for descriptors handled by this SQLite sink.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static bool
BatchSupports(const Ns_DbBatchColumn *c)
{
    const char *r = c->refinement, *p = c->representation;

    if (strcmp(c->type, "null") == 0) {
        return r == NULL && p == NULL;
    }
    if (strcmp(c->type, "boolean") == 0) {
        return r == NULL && p == NULL;
    }
    if (strcmp(c->type, "string") == 0) {
        if (r != NULL && strcmp(r, "int64_or_empty_text") == 0) {
            return p != NULL && strcmp(p, "integer_decimal") == 0;
        }
        if (r != NULL && strcmp(r, "hex_or_empty_text") == 0) {
            return p != NULL && strcmp(p, "hex") == 0;
        }
        if (r != NULL && strcmp(r, "encoded_binary") == 0) {
            return p != NULL && strcmp(p, "hex") == 0;
        }
        if (r != NULL && strcmp(r, "accesslog_time") == 0) {
            return p != NULL && strcmp(p, "nslog_timestamp") == 0;
        }
        return r == NULL
               && (p == NULL || strcmp(p, "decoded_utf8") == 0 || strcmp(p, "nslog_timestamp") == 0
                   || strcmp(p, "nslog_fields") == 0);
    }
    if (strcmp(c->type, "number") != 0) {
        return false;
    }
    if (r == NULL) {
        return p == NULL || strcmp(p, "integer_decimal") == 0;
    }
    if (strcmp(r, "float64") == 0) {
        return p != NULL && strcmp(p, "decimal") == 0;
    }
    if (strcmp(r, "int32") == 0 || strcmp(r, "int64") == 0) {
        return p == NULL || strcmp(p, "integer_decimal") == 0;
    }
    if (strcmp(r, "duration_us") == 0) {
        return p != NULL && strcmp(p, "seconds_decimal") == 0;
    }
    if (strcmp(r, "datetime_us") == 0) {
        return p != NULL && strcmp(p, "unix_seconds_decimal") == 0;
    }
    return false;
}

/*
 *----------------------------------------------------------------------
 *
 * BatchCapabilities --
 *
 *      Describe native SQLite batch conversion and insertion capabilities.
 *
 * Results:
 *      New capability dictionary using ordinary Tcl strings.
 *
 * Side effects:
 *      Allocates the dictionary, keys and description strings.
 *
 *----------------------------------------------------------------------
 */
static Tcl_Obj *
BatchCapabilities(void)
{
    Tcl_Obj *d = Tcl_NewDictObj();

    (void)Tcl_DictObjPut(NULL, d,
                         NEW_LITERAL_OBJ("baseTypes"),
                         NEW_LITERAL_OBJ("string number boolean null"));
    (void)Tcl_DictObjPut(NULL, d,
                         NEW_LITERAL_OBJ("refinements"),
                         NEW_LITERAL_OBJ("int32 int64 float64 duration_us datetime_us accesslog_time encoded_binary int64_or_empty_text hex_or_empty_text"));
    (void)Tcl_DictObjPut(NULL, d,
                         NEW_LITERAL_OBJ("representations"),
                         NEW_LITERAL_OBJ("compact-schema-lexical"));
    (void)Tcl_DictObjPut(NULL, d,
                         NEW_LITERAL_OBJ("conversion"),
                         NEW_LITERAL_OBJ("checked-int64 exact-microseconds utf8-text hex-blob"));
    (void)Tcl_DictObjPut(NULL, d,
                         NEW_LITERAL_OBJ("affinities"),
                         NEW_LITERAL_OBJ("validated-before-insertion"));
    return d;
}

/*
 *----------------------------------------------------------------------
 *
 * BatchTransaction --
 *
 *      Determine whether the handle has an active SQLite transaction.
 *
 * Results:
 *      Batch transaction state.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static Ns_DbBatchTransaction
BatchTransaction(Ns_DbHandle *h)
{
    Connection *c = h->connection;

    if (!h->connected || c == NULL || c->db == NULL) {
        return NS_DB_BATCH_UNKNOWN;
    }
    return sqlite3_get_autocommit(c->db) ? NS_DB_BATCH_IDLE : NS_DB_BATCH_ACTIVE;
}

/*
 *----------------------------------------------------------------------
 *
 * BatchFail --
 *
 *      Report a sink error with row and column context.
 *
 * Results:
 *      TCL_ERROR.
 *
 * Side effects:
 *      Sets the database exception, Tcl result and structured error code.
 *
 *----------------------------------------------------------------------
 */
static int
BatchFail(Tcl_Interp *interp, Ns_DbHandle *h, const char *code, Tcl_WideInt row, const char *column,
          const char *message)
{
    char     position[32];
    Tcl_Obj *error = Tcl_ObjPrintf("batch row %" TCL_LL_MODIFIER "d field %s: %s", row,
                                   column == NULL ? "<schema>" : column, message);

    Ns_DbSetException(h, "NSDB", Tcl_GetString(error));
    Tcl_SetObjResult(interp, error);
    snprintf(position, sizeof(position), "%" TCL_LL_MODIFIER "d", row);
    Tcl_SetErrorCode(interp, "NS_DB", "BATCH", code, position, column == NULL ? "" : column, NULL);
    return TCL_ERROR;
}

/*
 *----------------------------------------------------------------------
 *
 * BatchInteger --
 *
 *      Convert a lexical integer or decimal seconds to a checked int64.
 *      Use integer arithmetic without floating point, leaving the source
 *      byte sequence unchanged.
 *
 * Results:
 *      True on exact conversion, false on syntax, precision or range failure.
 *
 * Side effects:
 *      Writes the converted value on success.
 *
 *----------------------------------------------------------------------
 */
static bool
BatchInteger(const unsigned char *s, size_t n, bool micros, sqlite3_int64 *out)
{
    size_t   i = 0, digits = 0, places = 0;
    bool     negative = false;
    uint64_t value = 0, limit, fraction = 0;

    if (n == 0u) {
        return false;
    }
    if (s[i] == '-') {
        negative = true;
        i++;
    }
    if (i + 1u < n && s[i] == '0' && s[i + 1u] >= '0' && s[i + 1u] <= '9') {
        return false;
    }
    limit = (uint64_t)INT64_MAX + (negative ? 1u : 0u);
    while (i < n && s[i] >= '0' && s[i] <= '9') {
        unsigned d = s[i++] - '0';
        if (value > (limit - d) / 10u) {
            return false;
        }
        value = value * 10u + d;
        digits++;
    }
    if (!digits) {
        return false;
    }
    if (micros) {
        if (value > limit / 1000000u) {
            return false;
        }
        value *= 1000000u;
        if (i < n && s[i] == '.') {
            i++;
            while (i < n && s[i] >= '0' && s[i] <= '9') {
                unsigned d = s[i++] - '0';
                if (places < 6u) {
                    fraction = fraction * 10u + d;
                } else if (d != 0u) {
                    return false;
                }
                places++;
            }
            if (places == 0u) {
                return false;
            }
            while (places++ < 6u) {
                fraction *= 10u;
            }
        }
        if (value > limit - fraction) {
            return false;
        }
        value += fraction;
    }
    if (i != n) {
        return false;
    }
    *out = negative ? (value == (uint64_t)INT64_MAX + 1u ? INT64_MIN : -(sqlite3_int64)value)
                    : (sqlite3_int64)value;
    return true;
}

/*
 *----------------------------------------------------------------------
 *
 * BatchTimestamp --
 *
 *      Convert an access-log calendar timestamp to UTC microseconds,
 *      independent of locale and timezone settings. Gregorian arithmetic
 *      remains integral; the original lexical value in the batch is unchanged.
 *
 * Results:
 *      True for a valid, representable timestamp.
 *
 * Side effects:
 *      Writes the converted value on success using integer arithmetic.
 *
 *----------------------------------------------------------------------
 */
static bool
BatchTimestamp(const unsigned char *s, size_t n, sqlite3_int64 *out)
{
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    static const int  monthDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int               year = 0, day, month = -1, hour, minute, second, zoneHour, zoneMinute;
    int64_t           days;
    bool              leap;

    if (BatchInteger(s, n, true, out)) {
        return true;
    }
    if (n != 26u || s[2] != '/' || s[6] != '/' || s[11] != ':' || s[14] != ':' || s[17] != ':'
        || s[20] != ' ' || (s[21] != '+' && s[21] != '-')) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (i == 2u || (i >= 3u && i <= 6u) || i == 11u || i == 14u || i == 17u || i == 20u
            || i == 21u) {
            continue;
        }
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    for (int m = 0; m < 12; m++) {
        if (memcmp(s + 3, months + m * 3, 3) == 0) {
            month = m;
            break;
        }
    }
    for (size_t i = 7; i < 11; i++) {
        year = year * 10 + s[i] - '0';
    }
    day = (s[0] - '0') * 10 + s[1] - '0';
    hour = (s[12] - '0') * 10 + s[13] - '0';
    minute = (s[15] - '0') * 10 + s[16] - '0';
    second = (s[18] - '0') * 10 + s[19] - '0';
    zoneHour = (s[22] - '0') * 10 + s[23] - '0';
    zoneMinute = (s[24] - '0') * 10 + s[25] - '0';
    leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    if (year < 1 || month < 0 || day < 1 || day > monthDays[month] + (month == 1 && leap ? 1 : 0)
        || hour > 23 || minute > 59 || second > 59 || zoneHour > 23 || zoneMinute > 59) {
        return false;
    }
    days = (int64_t)365 * (year - 1970) + (year - 1) / 4 - 1969 / 4 - (year - 1) / 100 + 1969 / 100
           + (year - 1) / 400 - 1969 / 400;
    for (int m = 0; m < month; m++) {
        days += monthDays[m] + (m == 1 && leap ? 1 : 0);
    }
    days += day - 1;
    *out = (days * 86400 + hour * 3600 + minute * 60 + second
            - (s[21] == '+' ? 1 : -1) * (zoneHour * 3600 + zoneMinute * 60))
           * 1000000;
    return true;
}

/*
 *----------------------------------------------------------------------
 *
 * BatchQuote --
 *
 *      Append one safely quoted SQLite identifier.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Appends quoted identifier bytes to the SQL buffer.
 *
 *----------------------------------------------------------------------
 */
static void
BatchQuote(Tcl_DString *sql, const char *name)
{
    Tcl_DStringAppend(sql, "\"", 1);
    while (*name != '\0') {
        if (*name == '"') {
            Tcl_DStringAppend(sql, "\"", 1);
        }
        Tcl_DStringAppend(sql, name++, 1);
    }
    Tcl_DStringAppend(sql, "\"", 1);
}

enum { B_AFF_INTEGER, B_AFF_TEXT, B_AFF_BLOB, B_AFF_REAL, B_AFF_NUMERIC };

/*
 *----------------------------------------------------------------------
 *
 * BatchAffinity --
 *
 *      Classify a declared SQLite column type by affinity.
 *
 * Results:
 *      SQLite affinity category.
 *
 * Side effects:
 *      Allocates and releases a temporary uppercase type string.
 *
 *----------------------------------------------------------------------
 */
static int
BatchAffinity(const char *type)
{
    Tcl_DString upper;
    int         result = B_AFF_NUMERIC;

    Tcl_DStringInit(&upper);
    Tcl_DStringAppend(&upper, type, -1);
    Ns_StrToUpper(upper.string);
    if (strstr(upper.string, "INT") != NULL) {
        result = B_AFF_INTEGER;
    } else if (strstr(upper.string, "CHAR") != NULL || strstr(upper.string, "CLOB") != NULL
               || strstr(upper.string, "TEXT") != NULL) {
        result = B_AFF_TEXT;
    } else if (*type == '\0' || strstr(upper.string, "BLOB") != NULL) {
        result = B_AFF_BLOB;
    } else if (strstr(upper.string, "REAL") != NULL || strstr(upper.string, "FLOA") != NULL
               || strstr(upper.string, "DOUB") != NULL) {
        result = B_AFF_REAL;
    }
    Tcl_DStringFree(&upper);
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * BatchHex --
 *
 *      Decode one hexadecimal digit.
 *
 * Results:
 *      Digit value, or a negative value for invalid input.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
BatchHex(unsigned char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/*
 *----------------------------------------------------------------------
 *
 * BatchInsert --
 *
 *      Insert lexical batch rows using validated native SQLite bindings.
 *
 * Results:
 *      TCL_OK with the inserted count, or TCL_ERROR.
 *
 * Side effects:
 *      Writes in the caller transaction and finalizes statements. Earlier
 *      rows remain pending on error; the caller must roll back.
 *
 *----------------------------------------------------------------------
 */
static int
BatchInsert(Tcl_Interp *interp, Ns_DbHandle *handle, const Ns_DbBatch *batch, Tcl_Obj *table,
            const Ns_DbBatchMapping *map, size_t mapped, Tcl_WideInt *inserted)
{
    Connection *connection = handle->connection;

    sqlite3      *db = connection->db;
    sqlite3_stmt *stmt = NULL;
    Tcl_Obj     **parts;
    TCL_SIZE_T    nParts;
    Tcl_DString   sql, utf;
    Tcl_Encoding  encoding = Tcl_GetEncoding(interp, "utf-8");
    int           result = TCL_ERROR, rc, step = SQLITE_DONE, *affinity = ns_calloc(mapped, sizeof(int));
    bool         *found = ns_calloc(mapped, sizeof(bool));
    const char   *database = "main", *tableName, *column = NULL;
    Tcl_WideInt  current = -1;

    Tcl_DStringInit(&sql);
    Tcl_DStringInit(&utf);
    *inserted = 0;
    
    if (handle->statement != NULL) {
        Context *context = handle->statement;

        if (context->spPending || context->ncolumns != 0u) {
            BatchFail(interp, handle, "INSERT", -1, NULL, "conflicting prepared/result operation");
            goto finish;
        }
        if (DbCancel(handle) != NS_OK) {
            BatchFail(interp, handle, "INSERT", -1, NULL,
                      Tcl_DStringValue(&handle->dsExceptionMsg));
            goto finish;
        }
    }
    Tcl_DStringSetLength(&handle->dsExceptionMsg, 0);
    handle->cExceptionCode[0] = '\0';
    if (Tcl_ListObjGetElements(interp, table, &nParts, &parts) != TCL_OK || nParts < 1
        || nParts > 2) {
        goto finish;
    }
    
    tableName = Tcl_GetString(parts[nParts - 1]);
    if (nParts == 2) {
        database = Tcl_GetString(parts[0]);
    }
    if (*database == '\0' || *tableName == '\0') {
        BatchFail(interp, handle, "MAPPING", -1, NULL, "empty table identifier");
        goto finish;
    }

    /*
     * Resolve SQLite's temp-before-main rule for unqualified table names.
     */
    for (int attempt = nParts == 1 ? 0 : 1; attempt < 2; attempt++) {
        const char *schema = nParts == 1 && attempt == 0 ? "temp" : database;

        Tcl_DStringSetLength(&sql, 0);
        Tcl_DStringAppend(&sql, "PRAGMA ", -1);
        BatchQuote(&sql, schema);
        Tcl_DStringAppend(&sql, ".table_xinfo(", -1);
        BatchQuote(&sql, tableName);
        Tcl_DStringAppend(&sql, ")", 1);
        Tcl_UtfToExternalDString(encoding, sql.string, sql.length, &utf);
        if (utf.length > INT_MAX) {
            BatchFail(interp, handle, "MAPPING", -1, NULL, "SQL statement exceeds SQLite length limit");
            goto finish;
        }
        rc = sqlite3_prepare_v2(db, utf.string, (int)utf.length, &stmt, NULL);
        Tcl_DStringFree(&utf);
        Tcl_DStringInit(&utf);
        if (rc != SQLITE_OK) {
            BatchFail(interp, handle, "MAPPING", -1, NULL, sqlite3_errmsg(db));
            goto finish;
        }
        step = sqlite3_step(stmt);
        if (step == SQLITE_ROW) {
            database = schema;
            break;
        }
        if (step != SQLITE_DONE) {
            BatchFail(interp, handle, "MAPPING", -1, NULL, sqlite3_errmsg(db));
            goto finish;
        }
        sqlite3_finalize(stmt);
        stmt = NULL;
    }
    if (stmt == NULL) {
        BatchFail(interp, handle, "MAPPING", -1, NULL, "target table does not exist");
        goto finish;
    }
    while (step == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(stmt, 1),
                   *decl = (const char *)sqlite3_column_text(stmt, 2);

        for (size_t c = 0; c < mapped; c++) {
            Tcl_DString nameUtf;

            Tcl_ExternalToUtfDString(encoding, name, -1, &nameUtf);
            if (sqlite3_stricmp(map[c].destination, nameUtf.string) == 0) {
                if (sqlite3_column_int(stmt, 6) != 0) {
                    Tcl_DStringFree(&nameUtf);
                    BatchFail(interp, handle, "MAPPING", -1, map[c].destination,
                              "generated or hidden target column");
                    goto finish;
                }
                found[c] = true;
                affinity[c] = BatchAffinity(decl == NULL ? "" : decl);
            }
            Tcl_DStringFree(&nameUtf);
        }
        step = sqlite3_step(stmt);
    }
    if (step != SQLITE_DONE) {
        BatchFail(interp, handle, "MAPPING", -1, NULL, sqlite3_errmsg(db));
        goto finish;
    }
    rc = sqlite3_finalize(stmt);
    stmt = NULL;
    if (rc != SQLITE_OK) {
        BatchFail(interp, handle, "MAPPING", -1, NULL, sqlite3_errmsg(db));
        goto finish;
    }
    for (size_t c = 0; c < mapped; c++) {
        const Ns_DbBatchColumn *field = Ns_DbBatchGetColumn(batch, map[c].source);
        bool binary = field->refinement != NULL && strcmp(field->refinement, "encoded_binary") == 0;
        bool nativeTime = field->refinement != NULL
                          && strcmp(field->refinement, "accesslog_time") == 0
                          && (affinity[c] == B_AFF_INTEGER || affinity[c] == B_AFF_NUMERIC);
        bool real = field->refinement != NULL && strcmp(field->refinement, "float64") == 0;
        bool integerOrEmpty = field->refinement != NULL
                              && strcmp(field->refinement, "int64_or_empty_text") == 0;
        bool hexOrEmpty = field->refinement != NULL
                          && strcmp(field->refinement, "hex_or_empty_text") == 0;
        bool text = strcmp(field->type, "string") == 0 && !binary && !nativeTime
                    && !integerOrEmpty && !hexOrEmpty;
        bool lexicalNumber = strcmp(field->type, "number") == 0 && field->refinement == NULL
                             && affinity[c] == B_AFF_TEXT;

        if (!found[c]) {
            BatchFail(interp, handle, "MAPPING", -1, map[c].destination,
                      "destination column not found");
            goto finish;
        }
        if (strcmp(field->type, "null") != 0 && !lexicalNumber
            && ((integerOrEmpty && affinity[c] != B_AFF_INTEGER && affinity[c] != B_AFF_BLOB)
                || (hexOrEmpty && affinity[c] != B_AFF_TEXT && affinity[c] != B_AFF_BLOB)
                || (binary && affinity[c] != B_AFF_BLOB && affinity[c] != B_AFF_TEXT)
                || (real && affinity[c] != B_AFF_REAL && affinity[c] != B_AFF_BLOB)
                || (text && affinity[c] != B_AFF_TEXT && affinity[c] != B_AFF_BLOB)
                || (!text && !binary && !real && !integerOrEmpty && !hexOrEmpty
                    && (affinity[c] == B_AFF_REAL || affinity[c] == B_AFF_TEXT)))) {
            BatchFail(interp, handle, "TYPE_MISMATCH", -1, map[c].destination,
                      "target affinity can coerce or lose the requested type/precision");
            goto finish;
        }
    }
    Tcl_DStringSetLength(&sql, 0);
    Tcl_DStringAppend(&sql, "INSERT INTO ", -1);
    BatchQuote(&sql, database);
    Tcl_DStringAppend(&sql, ".", 1);
    BatchQuote(&sql, tableName);
    Tcl_DStringAppend(&sql, " (", 2);
    for (size_t c = 0; c < mapped; c++) {
        if (c) {
            Tcl_DStringAppend(&sql, ",", 1);
        }
        BatchQuote(&sql, map[c].destination);
    }
    Tcl_DStringAppend(&sql, ") VALUES (", -1);
    for (size_t c = 0; c < mapped; c++) {
        Tcl_DStringAppend(&sql, c ? ",?" : "?", -1);
    }
    Tcl_DStringAppend(&sql, ")", 1);
    Tcl_UtfToExternalDString(encoding, sql.string, sql.length, &utf);
    if (utf.length > INT_MAX) {
        BatchFail(interp, handle, "MAPPING", -1, NULL, "SQL statement exceeds SQLite length limit");
        goto finish;
    }
    if ((size_t)utf.length != strlen(utf.string)
        || sqlite3_prepare_v2(db, utf.string, (int)utf.length, &stmt, NULL) != SQLITE_OK) {
        BatchFail(interp, handle, "MAPPING", -1, NULL, sqlite3_errmsg(db));
        goto finish;
    }
    for (size_t r = 0; r < Ns_DbBatchRowCount(batch); r++) {
        current = (Tcl_WideInt)r;
        for (size_t c = 0; c < mapped; c++) {
            Ns_DbBatchValue         v;
            const Ns_DbBatchColumn *field = Ns_DbBatchGetColumn(batch, map[c].source);
            sqlite3_int64           integer;
            bool                    micros = field->refinement != NULL
                                             && (strcmp(field->refinement, "duration_us") == 0
                                                 || strcmp(field->refinement, "datetime_us") == 0);

            column = field->name;
            if (Ns_DbBatchGetValue(batch, r, map[c].source, &v) != NS_OK || v.length > INT_MAX) {
                BatchFail(interp, handle, "CONVERSION", current, column,
                          "invalid or oversized provider value");
                goto finish;
            }
            if (v.isNull) {
                rc = sqlite3_bind_null(stmt, (int)c + 1);
            } else if (field->refinement != NULL
                       && (strcmp(field->refinement, "int64_or_empty_text") == 0
                           || strcmp(field->refinement, "hex_or_empty_text") == 0)
                       && v.length == 0u) {
                /* Explicit union refinements preserve legacy empty TEXT. */
                rc = sqlite3_bind_text(stmt, (int)c + 1, "", 0, SQLITE_STATIC);
            } else if (field->refinement != NULL
                       && strcmp(field->refinement, "int64_or_empty_text") == 0) {
                if (!BatchInteger(v.bytes, v.length, false, &integer)) {
                    BatchFail(interp, handle, "CONVERSION", current, column,
                              "invalid or out-of-range int64 value");
                    goto finish;
                }
                rc = sqlite3_bind_int64(stmt, (int)c + 1, integer);
            } else if (strcmp(field->type, "string") == 0 && field->refinement != NULL
                       && (strcmp(field->refinement, "encoded_binary") == 0
                           || strcmp(field->refinement, "hex_or_empty_text") == 0)) {
                size_t         n = v.length / 2u;
                unsigned char *blob = ns_malloc(n == 0u ? 1u : n);

                if (v.length % 2u != 0u) {
                    ns_free(blob);
                    BatchFail(interp, handle, "CONVERSION", current, column, "invalid hex length");
                    goto finish;
                }
                for (size_t j = 0; j < n; j++) {
                    int a = BatchHex(v.bytes[j * 2u]), b = BatchHex(v.bytes[j * 2u + 1u]);

                    if (a < 0 || b < 0) {
                        ns_free(blob);
                        BatchFail(interp, handle, "CONVERSION", current, column,
                                  "invalid hex value");
                        goto finish;
                    }
                    blob[j] = (unsigned char)((a << 4) | b);
                }
                rc = sqlite3_bind_blob(stmt, (int)c + 1, blob, (int)n, SQLITE_TRANSIENT);
                ns_free(blob);
            } else if (field->refinement != NULL && strcmp(field->refinement, "accesslog_time") == 0
                       && (affinity[c] == B_AFF_INTEGER || affinity[c] == B_AFF_NUMERIC)) {
                if (!BatchTimestamp(v.bytes, v.length, &integer)) {
                    BatchFail(interp, handle, "CONVERSION", current, column,
                              "invalid or out-of-range access-log timestamp");
                    goto finish;
                }
                rc = sqlite3_bind_int64(stmt, (int)c + 1, integer);
            } else if (field->refinement != NULL && strcmp(field->refinement, "float64") == 0) {
                Tcl_Obj *value = Tcl_NewStringObj((const char *)v.bytes, (TCL_SIZE_T)v.length);
                double real;
                int status;

                Tcl_IncrRefCount(value);
                status = Tcl_GetDoubleFromObj(interp, value, &real);
                Tcl_DecrRefCount(value);
                if (status != TCL_OK || !isfinite(real)) {
                    BatchFail(interp, handle, "CONVERSION", current, column,
                              "invalid or non-finite float64 value");
                    goto finish;
                }
                rc = sqlite3_bind_double(stmt, (int)c + 1, real);
            } else if (strcmp(field->type, "string") == 0
                       || (strcmp(field->type, "number") == 0 && field->refinement == NULL
                           && affinity[c] == B_AFF_TEXT)) {
                rc = sqlite3_bind_text(stmt, (int)c + 1, (const char *)v.bytes, (int)v.length,
                                       SQLITE_STATIC);
            } else {
                if (strcmp(field->type, "boolean") == 0) {
                    if (v.length == 4u && memcmp(v.bytes, "true", 4u) == 0) {
                        integer = 1;
                    } else if (v.length == 5u && memcmp(v.bytes, "false", 5u) == 0) {
                        integer = 0;
                    } else {
                        BatchFail(interp, handle, "CONVERSION", current, column, "invalid boolean");
                        goto finish;
                    }
                } else if (!BatchInteger(v.bytes, v.length, micros, &integer)
                           || (field->refinement != NULL && strcmp(field->refinement, "int32") == 0
                               && (integer < INT32_MIN || integer > INT32_MAX))) {
                    BatchFail(
                        interp, handle, "CONVERSION", current, column,
                        "integer overflow, unsupported syntax or inexact microsecond conversion");
                    goto finish;
                }
                rc = sqlite3_bind_int64(stmt, (int)c + 1, integer);
            }
            if (rc != SQLITE_OK) {
                BatchFail(interp, handle, "INSERT", current, column, sqlite3_errmsg(db));
                goto finish;
            }
        }
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            BatchFail(interp, handle, "INSERT", current, NULL, sqlite3_errmsg(db));
            goto finish;
        }
        *inserted += sqlite3_changes64(db);
        if (sqlite3_reset(stmt) != SQLITE_OK || sqlite3_clear_bindings(stmt) != SQLITE_OK) {
            BatchFail(interp, handle, "INSERT", current, NULL, sqlite3_errmsg(db));
            goto finish;
        }
    }
    rc = sqlite3_finalize(stmt);
    stmt = NULL;
    if (rc != SQLITE_OK) {
        BatchFail(interp, handle, "INSERT", current, NULL, sqlite3_errmsg(db));
        goto finish;
    }
    connection->affected = *inserted;
    connection->nrows = *inserted;
    result = TCL_OK;
finish:
    if (stmt != NULL) {
        sqlite3_finalize(stmt);
    }
    Tcl_FreeEncoding(encoding);
    ns_free(affinity);
    ns_free(found);
    Tcl_DStringFree(&sql);
    Tcl_DStringFree(&utf);
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * DbBatchOps --
 *
 *      Return the native SQLite batch operations for driver registration.
 *
 * Results:
 *      Pointer to the immutable driver operations table.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

static const Ns_DbBatchDriverOps *
DbBatchOps(void)
{
    return &batchOps;
}
#endif


/*
 *----------------------------------------------------------------------
 *
 * Ns_DbDriverInit --
 *
 *	Database driver module initialization routine.
 *
 * Results:
 *	NS_OK/NS_ERROR.
 *
 * Side effects:
 *	Database driver is registered.
 *
 *----------------------------------------------------------------------
 */

NS_EXPORT Ns_ReturnCode
Ns_DbDriverInit(const char *driver, const char *UNUSED(configPath))
{
    SqliteScanDebugSeverity = Ns_CreateLogSeverity("Debug(sqlite-scan)");
    if (driver == NULL) {
        Ns_Log(Bug, "nsdbsqlite: Ns_DbDriverInit() called with NULL driver name.");
        return NS_ERROR;
    }
    if (Ns_DbRegisterDriver(driver, dbProcs) != NS_OK) {
        Ns_Log(Error, "nsdbsqlite: could not register the '%s' driver.", driver);
        return NS_ERROR;
    }
    if (DbConfigureDatasources(driver) != NS_OK) {
        return NS_ERROR;
    }
    Ns_Log(Notice, "nsdbsqlite: version %s loaded, based on SQLite %s (headers %s)",
           DRIVER_VERSION, sqlite3_libversion(), SQLITE_VERSION);
    return NS_OK;
}

/* nsdb loads the driver before copying datasource values into its pools. */
static Ns_ReturnCode
DbConfigureDatasources(const char *driver)
{
    const Ns_Set *pools = Ns_ConfigGetSection("ns/db/pools");
    size_t i;
    bool directoryReady = NS_FALSE;

    for (i = 0u; pools != NULL && i < Ns_SetSize(pools); i++) {
        const char *section = Ns_ConfigGetPath(NULL, NULL, "db", "pool",
                                               Ns_SetKey(pools, i), NS_SENTINEL);
        const char *poolDriver, *source;
        Tcl_DString path, normalized;

        if (section == NULL) {
            continue;
        }
        poolDriver = Ns_ConfigGetValue(section, "driver");
        if (poolDriver == NULL || !STREQ(poolDriver, driver)) {
            continue;
        }
        {
            PoolPolicy policy;

            if (DbPoolPolicyRead(Ns_SetKey(pools, i), &policy) != NS_OK) {
                return NS_ERROR;
            }
#ifndef SQLITE_ENABLE_STMT_SCANSTATUS
            if (policy.statementScanStatus) {
                Ns_Log(Warning, "nsdbsqlite: pool '%s' requests statementScanStatus, but SQLite was built without scan-status support; setting ignored",
                       Ns_SetKey(pools, i));
            }
#endif
        }
        source = Ns_ConfigGetValue(section, "datasource");
        /* Missing datasources are rejected by nsdb. Preserve SQLite's special
         * names, URI spelling, and explicitly supplied absolute paths.
         */
        if (source == NULL || *source == '\0' || STREQ(source, ":memory:")
            || strncmp(source, "file:", 5u) == 0 || Ns_PathIsAbsolute(source)) {
            continue;
        }
        Tcl_DStringInit(&path);
        Tcl_DStringInit(&normalized);
        if (!directoryReady) {
            struct stat st;
            int level;

            /* Only provision the standard root, never datasource subdirectories. */
            for (level = 0; level < 2; level++) {
                Ns_MakePath(&path, Ns_InfoHomePath(), "data",
                            level == 0 ? NULL : "sqlite", NS_SENTINEL);
                if (Ns_RequireDirectory(Tcl_DStringValue(&path)) != NS_OK
                    || !Ns_Stat(Tcl_DStringValue(&path), &st)
                    || !S_ISDIR(st.st_mode)) {
                    Ns_Log(Error, "nsdbsqlite: required data directory '%s' is unavailable",
                           Tcl_DStringValue(&path));
                    Tcl_DStringFree(&normalized);
                    Tcl_DStringFree(&path);
                    return NS_ERROR;
                }
                Tcl_DStringSetLength(&path, 0);
            }
            directoryReady = NS_TRUE;
        }
        Ns_MakePath(&path, Ns_InfoHomePath(), "data", "sqlite", source, NS_SENTINEL);
        Ns_NormalizePath(&normalized, Tcl_DStringValue(&path));
        Ns_SetIUpdate(Ns_ConfigGetSection(section), "datasource",
                      Tcl_DStringValue(&normalized));
        Tcl_DStringFree(&normalized);
        Tcl_DStringFree(&path);
    }
    return NS_OK;
}

static int DbInterpInit(Tcl_Interp * interp, const void *UNUSED(arg))
{
    TCL_CREATEOBJCOMMAND(interp, "ns_sqlite", DbObjCmd, NULL, NULL);
    return NS_OK;
}

static Ns_ReturnCode DbServerInit(char *server, char *UNUSED(module), char *UNUSED(driver))
{
    Ns_TclRegisterTrace(server, DbInterpInit, NULL, NS_TCL_TRACE_CREATE);
    return NS_OK;
}

/*
 *----------------------------------------------------------------------
 *
 * DbPoolPolicyRead --
 *
 *      Validate the SQLite subsection of a pool before opening its database.
 *      Named values are case-insensitive; numeric limits match SQLite's API.
 *
 * Results:
 *      NS_OK, or NS_ERROR with a pool/key diagnostic. No database is opened.
 *
 * Side effects:
 *      None, apart from configuration diagnostics.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
DbPoolPolicyRead(const char *pool, PoolPolicy *policy)
{
    const char *section;

    memset(policy, 0, sizeof(PoolPolicy));
    if (pool == NULL) {
        return NS_OK;
    }
    section = Ns_ConfigGetPath(NULL, NULL, "db", "pool", pool, NS_SENTINEL);
    for (size_t i = 0; i < PolicyCount; i++) {
        const PolicySpec *spec = &policySpecs[i];
        const char       *text = Ns_ConfigGetValue(section, spec->key);
        Tcl_WideInt       value = 0;
        bool              valid = NS_FALSE;

        if (text == NULL) {
            continue;
        }
        if (spec->names != NULL) {
            for (size_t j = 0; spec->names[j] != NULL; j++) {
                if (STRIEQ(text, spec->names[j])) {
                    value = (Tcl_WideInt)j;
                    valid = NS_TRUE;
                    break;
                }
            }
        } else {
            Tcl_Obj *obj = Tcl_NewStringObj(text, -1);

            Tcl_IncrRefCount(obj);
            if (Tcl_GetWideIntFromObj(NULL, obj, &value) == TCL_OK
                && value >= spec->minimum && value <= spec->maximum) {
                valid = NS_TRUE;
            }
            Tcl_DecrRefCount(obj);
        }
        if (!valid) {
            Ns_Log(Error, "nsdbsqlite: invalid pool policy %s/%s", section, spec->key);
            return NS_ERROR;
        }
        policy->configured[i] = NS_TRUE;
        policy->values[i] = i == PolicyCache ? -(sqlite3_int64)value : (sqlite3_int64)value;
    }
    {
        const char *text = Ns_ConfigGetValue(section, "statementScanStatus");

        if (text != NULL) {
            Tcl_Obj *obj = Tcl_NewStringObj(text, -1);
            int enabled;

            Tcl_IncrRefCount(obj);
            if (Tcl_GetBooleanFromObj(NULL, obj, &enabled) != TCL_OK) {
                Tcl_DecrRefCount(obj);
                Ns_Log(Error, "nsdbsqlite: invalid pool policy %s/statementScanStatus", section);
                return NS_ERROR;
            }
            Tcl_DecrRefCount(obj);
            policy->statementScanStatus = enabled != 0;
        }
    }
    return NS_OK;
}

/*
 *----------------------------------------------------------------------
 *
 * DbPoolPolicyValue --
 *
 *      Read a policy PRAGMA without changing the connection or checkpointing.
 *
 * Results:
 *      SQLITE_OK and the numeric value (journal mode uses its name index), or
 *      an SQLite result code. Statements are finalized on every path.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
DbPoolPolicyValue(sqlite3 *db, PolicyIndex index, sqlite3_int64 *value)
{
    sqlite3_stmt *statement = NULL;
    char          sql[96];
    int           rc;

    sqlite3_snprintf((int)sizeof(sql), sql, "PRAGMA main.%s", policySpecs[index].pragma);
    rc = sqlite3_prepare_v2(db, sql, -1, &statement, NULL);
    if (rc == SQLITE_OK) {
        rc = sqlite3_step(statement);
        if (rc == SQLITE_ROW) {
            if (index == PolicyJournal) {
                const char *text = (const char *)sqlite3_column_text(statement, 0);

                rc = SQLITE_ERROR;
                for (size_t i = 0; journalNames[i] != NULL; i++) {
                    if (text != NULL && STRIEQ(text, journalNames[i])) {
                        *value = (sqlite3_int64)i;
                        rc = SQLITE_OK;
                        break;
                    }
                }
            } else {
                *value = sqlite3_column_int64(statement, 0);
                rc = SQLITE_OK;
            }
        } else if (rc == SQLITE_DONE) {
            rc = SQLITE_ERROR;
        }
    }
    if (statement != NULL) {
        int finalRc = sqlite3_finalize(statement);

        if (rc == SQLITE_OK) {
            rc = finalRc;
        }
    }
    return rc;
}

/*
 *----------------------------------------------------------------------
 *
 * DbPoolPolicyApply --
 *
 *      Install configured main-database/connection defaults on open and reset.
 *      Avoid changing values already in effect, especially journal mode.
 *
 * Results:
 *      NS_OK, or NS_ERROR with the SQLite/policy diagnostic on the handle.
 *
 * Side effects:
 *      Change configured PRAGMAs. A requested mode must be effective; SQLite's
 *      silent refusal (for example WAL for :memory:) is reported as an error.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
DbPoolPolicyApply(Ns_DbHandle *handle, const PoolPolicy *policy)
{
    sqlite3      *db = ((Connection *)handle->connection)->db;
    char          sql[128];

    for (size_t i = 0; i < PolicyCount; i++) {
        sqlite3_int64 current;
        int           rc;

        if (!policy->configured[i]) {
            continue;
        }
        rc = DbPoolPolicyValue(db, (PolicyIndex)i, &current);
        if (rc == SQLITE_OK && current == policy->values[i]) {
            continue;
        }
        if (rc == SQLITE_OK) {
            if (i == PolicyJournal) {
                sqlite3_snprintf((int)sizeof(sql), sql, "PRAGMA main.journal_mode=%s",
                                 journalNames[(size_t)policy->values[i]]);
            } else {
                sqlite3_snprintf((int)sizeof(sql), sql, "PRAGMA main.%s=%lld",
                                 policySpecs[i].pragma, (long long)policy->values[i]);
            }
            rc = sqlite3_exec(db, sql, NULL, NULL, NULL);
        }
        if (rc != SQLITE_OK || DbPoolPolicyValue(db, (PolicyIndex)i, &current) != SQLITE_OK
            || current != policy->values[i]) {
            Ns_Log(Error, "nsdbsqlite: cannot apply pool '%s' SQLite policy '%s': %s",
                   handle->poolname, policySpecs[i].key, sqlite3_errmsg(db));
            Ns_DbSetException(handle, "NSDB", "SQLite pool policy could not be applied");
            return NS_ERROR;
        }
    }
#ifdef SQLITE_ENABLE_STMT_SCANSTATUS
    {
        int enabled = 0;
        int expected = policy->statementScanStatus ? 1 : 0;
        int rc = sqlite3_db_config(db, SQLITE_DBCONFIG_STMT_SCANSTATUS, expected, &enabled);

        if (rc != SQLITE_OK || enabled != expected) {
            Ns_Log(Error, "nsdbsqlite: cannot apply pool '%s' SQLite policy 'statementScanStatus': %s",
                   handle->poolname, sqlite3_errmsg(db));
            Ns_DbSetException(handle, "NSDB", "SQLite pool policy could not be applied");
            return NS_ERROR;
        }
        ((Connection *)handle->connection)->statementScanStatus = enabled != 0;
    }
#else
    ((Connection *)handle->connection)->statementScanStatus = NS_FALSE;
#endif
    return NS_OK;
}

static const char *
DbName(void)
{
    return "sqlite";
}

static const char *
DbType(Ns_DbHandle *UNUSED(handle))
{
    return "sqlite";
}

#if NS_VERSION_NUM >= 50000
/* SQLite's client library and database engine are the same runtime library. */
static Tcl_Obj *
DbVersionInfo(Ns_DbHandle *UNUSED(handle))
{
    Tcl_Obj *dictObj = Tcl_NewDictObj();
    int version = sqlite3_libversion_number();

    Tcl_DictObjPut(NULL, dictObj,
                   Tcl_NewStringObj("clientversion", 13),
                   Tcl_NewIntObj(version));
    Tcl_DictObjPut(NULL, dictObj,
                   Tcl_NewStringObj("serverversion", 13),
                   Tcl_NewIntObj(version));
    return dictObj;
}
#endif

/* Preserve the SQLite diagnostic before finalizing a statement or connection. */
static void
DbError(Ns_DbHandle *handle, const char *operation)
{
    const char *message = sqlite3_errmsg(((Connection *)handle->connection)->db);

    Ns_Log(Error, "nsdbsqlite(%s): %s: %s", handle->poolname, operation, message);
    Ns_DbSetException(handle, "NSDB", message);
}

static Ns_ReturnCode
DbOpen(Ns_DbHandle *handle)
{
    sqlite3         *db = NULL;
    Connection      *connectionPtr;
    PoolPolicy       policy;
    const char      *section;
    const char      *readOnlySetting;
    bool             readOnly = NS_FALSE;
    int              rc;

    if (DbPoolPolicyRead(handle->poolname, &policy) != NS_OK) {
        Ns_DbSetException(handle, "NSDB", "invalid SQLite pool policy");
        return NS_ERROR;
    }
    section = Ns_ConfigGetPath(NULL, NULL, "db", "pool", handle->poolname, NS_SENTINEL);
    readOnlySetting = Ns_ConfigGetValue(section, "readOnly");
    if (readOnlySetting != NULL && !Ns_ConfigGetBool(section, "readOnly", &readOnly)) {
        Ns_Log(Error, "nsdbsqlite: invalid readOnly value for pool '%s'", handle->poolname);
        Ns_DbSetException(handle, "NSDB", "invalid readOnly pool setting");
        return NS_ERROR;
    }
    rc = sqlite3_open_v2(handle->datasource, &db,
                         readOnly ? SQLITE_OPEN_READONLY : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE),
                         NULL);

    if (rc != SQLITE_OK) {
        const char *message = db != NULL ? sqlite3_errmsg(db) : sqlite3_errstr(rc);

        Ns_Log(Error, "nsdbsqlite(%s): couldn't open '%s': %s",
               handle->poolname, handle->datasource, message);
        Ns_DbSetException(handle, "NSDB", message);
        if (db != NULL) {
            sqlite3_close(db);
        }
        return NS_ERROR;
    }

    connectionPtr = ns_calloc(1, sizeof(Connection));

    connectionPtr->db = db;
    handle->connection = connectionPtr;
    handle->connected = NS_TRUE;
    handle->statement = NULL;
    if (DbPoolPolicyApply(handle, &policy) != NS_OK) {
        sqlite3_close(db);
        ns_free(connectionPtr);
        handle->connection = NULL;
        handle->connected = NS_FALSE;
        return NS_ERROR;
    }

    return NS_OK;
}

static int
DbClose(Ns_DbHandle *handle)
{
    Connection      *connectionPtr = (Connection *)handle->connection;
    sqlite3         *db = connectionPtr->db;

    int status = DbCancel(handle);

    if (sqlite3_close(db) != SQLITE_OK) {
        DbError(handle, "closing database");
        return NS_ERROR;
    }
    ns_free(connectionPtr);
    handle->connection = NULL;
    handle->connected = NS_FALSE;

    return status;
}

/* SQLite already found the statement boundary; inspect only its unused tail.
 * Do not prepare the tail: some PRAGMAs have effects during preparation.
 */
static bool
DbSqlTailIsEmpty(const char *tail)
{
    const char *p = tail;

    while (*p != '\0') {
        /* SQLite's ASCII whitespace plus empty statement separators. */
        if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'
            || *p == '\f' || *p == ';') {
            p++;
        } else if (p[0] == '-' && p[1] == '-') {
            p += 2;
            while (*p != '\0' && *p != '\n') {
                p++;
            }
        } else if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p != '\0' && !(p[0] == '*' && p[1] == '/')) {
                p++;
            }
            /* SQLite accepts a block comment continuing to end of input. */
            if (*p != '\0') {
                p += 2;
            }
        } else {
            return NS_FALSE;
        }
    }
    return NS_TRUE;
}

/* Shared preparation keeps ordinary execution and the sp_* shim in sync. */
static Ns_ReturnCode
DbPrepare(Ns_DbHandle *handle, const char *sql)
{
    Connection *connectionPtr = (Connection *)handle->connection;
    Context *contextPtr;
    const char *tail;
    int rc;

    if (DbCancel(handle) != NS_OK) {
        return NS_ERROR;
    }
    contextPtr = ns_calloc(1, sizeof(Context));
    connectionPtr->nrows = 0;
    connectionPtr->affected = 0;
    contextPtr->totalBefore = sqlite3_total_changes64(connectionPtr->db);
    contextPtr->scanStatus = connectionPtr->statementScanStatus;
    if (contextPtr->scanStatus) {
        Ns_GetTime(&contextPtr->scanStartedAt);
    }
    handle->statement = contextPtr;

    rc = sqlite3_prepare_v2(connectionPtr->db, sql, -1, &contextPtr->stmt, &tail);
    if (rc != SQLITE_OK) {
        DbError(handle, "preparing SQL");
        DbCancel(handle);
        return NS_ERROR;
    }
    if (contextPtr->stmt == NULL) {
        Ns_DbSetException(handle, "NSDB", "no SQL statement");
        DbCancel(handle);
        return NS_ERROR;
    }
    if (!DbSqlTailIsEmpty(tail)) {
        Ns_DbSetException(handle, "NSDB", "SQL after the first statement is not supported");
        DbCancel(handle);
        return NS_ERROR;
    }
    contextPtr->ncolumns = (unsigned long)sqlite3_column_count(contextPtr->stmt);
    return NS_OK;
}

static int
DbExecutePrepared(Ns_DbHandle *handle)
{
    Connection *connectionPtr = (Connection *)handle->connection;
    sqlite3 *db = connectionPtr->db;
    Context *contextPtr = (Context *)handle->statement;

    if (contextPtr->ncolumns == 0) {
        handle->fetchingRows = NS_FALSE;
        if (sqlite3_step(contextPtr->stmt) != SQLITE_DONE) {
            DbError(handle, "executing SQL");
            DbCancel(handle);
            return NS_ERROR;
        }
        /* DDL and transaction commands leave sqlite3_changes unchanged. */
        if (sqlite3_total_changes64(db) != contextPtr->totalBefore) {
            connectionPtr->affected = sqlite3_changes64(db);
        }
        connectionPtr->nrows = connectionPtr->affected;
#ifdef SQLITE_ENABLE_STMT_SCANSTATUS
        if (contextPtr->scanStatus) {
            DbScanStatusLog(handle, contextPtr);
            contextPtr->scanStatusLogged = NS_TRUE;
        }
#endif
        return NS_DML;
    }
    handle->fetchingRows = NS_TRUE;
    return NS_ROWS;
}

static int
DbExec(Ns_DbHandle *handle, char *sql)
{
    if (DbPrepare(handle, sql) != NS_OK) {
        return NS_ERROR;
    }
    return DbExecutePrepared(handle);
}

#ifdef NS_DB_BIND_ABI
/* Resolve parameters by name in the prepared statement. Repeated names share
 * one SQLite binding; no value is ever concatenated into SQL text. */
static int
DbBindExec(Tcl_Interp *interp, Ns_DbHandle *handle, const char *sql,
                TCL_SIZE_T count, Tcl_Obj *const *names, Tcl_Obj *const *values,
                const Ns_DbBindValueType *types)
{
    Context *context;

    if (DbPrepare(handle, sql) != NS_OK) {return NS_ERROR;}
    context = handle->statement;
    if (sqlite3_bind_parameter_count(context->stmt) != count) {
        Tcl_SetObjResult(interp, Tcl_NewStringObj("unrecognized or positional SQL parameter", -1));
        DbCancel(handle);
        return NS_ERROR;
    }
    for (TCL_SIZE_T i = 0; i < count; i++) {
        const char *name = Tcl_GetString(names[i]);
        int index = 0, rc;

        if (name[0] == '?' && name[1] >= '1' && name[1] <= '9') {
            const char *p;

            /* Numbered markers identify slots directly. Asking SQLite for a
             * slot's name would itself search its internal name list. */
            for (p = name + 1; *p >= '0' && *p <= '9'; p++) {
                int digit = *p - '0';

                if (index > (INT_MAX - digit) / 10) {break;}
                index = index * 10 + digit;
            }
            if (*p != '\0' || index > count) {index = 0;}
        } else {
            const char *slotName = sqlite3_bind_parameter_name(context->stmt, (int)i + 1);

            /* Named callers retain verified first-occurrence and lookup paths. */
            index = slotName != NULL && strcmp(slotName, name) == 0
                    ? (int)i + 1 : sqlite3_bind_parameter_index(context->stmt, name);
        }

        if (index == 0) {
            Tcl_SetObjResult(interp, Tcl_NewStringObj("SQL parameter does not match bind plan", -1));
            DbCancel(handle);
            return NS_ERROR;
        }
        if (values[i] == NULL) {
            rc = sqlite3_bind_null(context->stmt, index);
        } else if (types != NULL && types[i] == NS_DB_BIND_BINARY) {
            TCL_SIZE_T length;
            const unsigned char *bytes = Tcl_GetByteArrayFromObj(values[i], &length);

            /* A non-NULL pointer is required for a zero-length BLOB. */
            rc = sqlite3_bind_blob64(context->stmt, index, length == 0 ? (const void *)"" : bytes,
                                     (sqlite3_uint64)length, SQLITE_TRANSIENT);
        } else {
            BoundText *textPtr = BoundTextGet(interp, values[i]);

            if (textPtr == NULL) {
                DbCancel(handle);
                return NS_ERROR;
            }
            rc = sqlite3_bind_text64(context->stmt, index, textPtr->bytes.string,
                                    (sqlite3_uint64)textPtr->bytes.length,
                                    SQLITE_TRANSIENT, SQLITE_UTF8);
            BoundTextRelease(textPtr);
        }
        if (rc != SQLITE_OK) {
            DbError(handle, "binding SQL value");
            DbCancel(handle);
            return NS_ERROR;
        }
    }
    return DbExecutePrepared(handle);
}
#endif

static Ns_Set *
DbBindRow(Ns_DbHandle *handle)
{
    Context         *contextPtr = (Context *) handle->statement;
    Ns_Set          *row = (Ns_Set *) handle->row;
    unsigned long    col;

    if (contextPtr == NULL || contextPtr->stmt == NULL
        || !handle->fetchingRows || contextPtr->ncolumns == 0) {
        Ns_DbSetException(handle, "NSDB", "no result data for row");
        return NULL;
    }

    for (col = 0; col < contextPtr->ncolumns; col++) {
        Ns_SetPut(row, sqlite3_column_name(contextPtr->stmt, (int)col), NULL);
    }

    return row;
}


static int
DbGetRow(Ns_DbHandle *handle, Ns_Set *row)
{
    Context         *contextPtr = (Context *) handle->statement;
    unsigned long   col;
    int             status;

    if (contextPtr == NULL || contextPtr->stmt == NULL || !handle->fetchingRows) {
        Ns_DbSetException(handle, "NSDB", "no rows waiting to fetch");
        return NS_ERROR;
    }

    if (contextPtr->ncolumns == 0) {
        Ns_DbSetException(handle, "NSDB", "no result data for row");
        DbCancel(handle);
        return NS_ERROR;
    }
    if (Ns_SetSize(row) != contextPtr->ncolumns) {
        Ns_DbSetException(handle, "NSDB", "row set does not match result columns");
        return NS_ERROR;
    }

    if ((status = sqlite3_step(contextPtr->stmt)) == SQLITE_DONE) {
        Connection *connectionPtr = (Connection *)handle->connection;

        /* RETURNING statements publish their affected count at completion. */
        if (sqlite3_total_changes64(connectionPtr->db) != contextPtr->totalBefore) {
            connectionPtr->affected = sqlite3_changes64(connectionPtr->db);
        }
#ifdef SQLITE_ENABLE_STMT_SCANSTATUS
        if (contextPtr->scanStatus) {
            DbScanStatusLog(handle, contextPtr);
            contextPtr->scanStatusLogged = NS_TRUE;
        }
#endif
        if (DbCancel(handle) != NS_OK) {
            return NS_ERROR;
        }
        return NS_END_DATA;
    }

    if (status != SQLITE_ROW) {
        DbError(handle, "fetching row");
        DbCancel(handle);
        return NS_ERROR;
    }

    ((Connection *)handle->connection)->nrows++;
    for (col = 0; col < contextPtr->ncolumns; col++) {
        const char *value = (const char *)sqlite3_column_text(contextPtr->stmt, (int)col);
        int         length = sqlite3_column_bytes(contextPtr->stmt, (int)col);

        Ns_SetPutValueSz(row, col, value != NULL ? value : "", (TCL_SIZE_T)length);
    }

    return NS_OK;
}

static int
DbGetRowCount(Ns_DbHandle *handle)
{
    const Connection *connectionPtr = (Connection *)handle->connection;

    if (connectionPtr->nrows > INT_MAX) {
        Ns_DbSetException(handle, "NSDB", "row count exceeds ns_db integer range");
        return NS_ERROR;
    }
    return (int)connectionPtr->nrows;
}

static int
DbFlush(Ns_DbHandle *handle)
{
    return DbCancel(handle);
}

/* Reset both explicit calls and connections being returned to the pool. */
static Ns_ReturnCode
DbResetHandle(Ns_DbHandle *handle)
{
    Connection *connectionPtr = (Connection *)handle->connection;
    sqlite3 *db = connectionPtr->db;

    Ns_ReturnCode status = DbCancel(handle);

    connectionPtr->nrows = 0;
    connectionPtr->affected = 0;
    /* SQLite tracks BEGIN and outermost SAVEPOINT transactions alike. */
    if (sqlite3_get_autocommit(db) == 0) {
        if (sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL) != SQLITE_OK) {
            DbError(handle, "rolling back unfinished transaction");
            return NS_ERROR;
        }
    }
    {
        PoolPolicy policy;

        if (DbPoolPolicyRead(handle->poolname, &policy) != NS_OK
            || DbPoolPolicyApply(handle, &policy) != NS_OK) {
            /* nsdb's pool return ignores reset errors; do not reuse bad state. */
            (void) DbClose(handle);
            return NS_ERROR;
        }
    }
    return status;
}


#ifdef SQLITE_ENABLE_STMT_SCANSTATUS
/*
 * Log bounded runtime scan information without exposing SQL text or bound values.
 * The caller invokes this before finalizing the statement.
 */
static void
DbScanStatusLog(Ns_DbHandle *handle, Context *contextPtr)
{
    enum { MaxScanStatusNodes = 32 };
    Tcl_DString scans;
    Ns_Time endTime, elapsed = {0, 0};
    const char *sql;
    unsigned long long fingerprint = 14695981039346656037ULL;
    sqlite3_int64 totalVisited = 0;
    int nodeCount = 0, truncated = 0;

    if (!contextPtr->scanStatus || contextPtr->stmt == NULL
        || !Ns_LogSeverityEnabled(SqliteScanDebugSeverity)) {
        return;
    }

    sql = sqlite3_sql(contextPtr->stmt);
    if (sql == NULL) {
        sql = "";
    }
    for (const unsigned char *p = (const unsigned char *)sql; *p != '\0'; p++) {
        fingerprint ^= (unsigned long long)*p;
        fingerprint *= 1099511628211ULL;
    }

    Tcl_DStringInit(&scans);
    for (int i = 0; i < MaxScanStatusNodes; i++) {
        sqlite3_int64 loops = -1, visited = -1, cycles = -1;
        double estimate = -1.0;
        const char *name = NULL, *explain = NULL;
        char nameText[257], explainText[513];
        char loopsText[32], visitedText[32], cyclesText[32], estimateText[32];
        Tcl_DString item;

        if (sqlite3_stmt_scanstatus_v2(contextPtr->stmt, i, SQLITE_SCANSTAT_NLOOP,
                                       SQLITE_SCANSTAT_COMPLEX, &loops) != 0) {
            break;
        }
        (void)sqlite3_stmt_scanstatus_v2(contextPtr->stmt, i, SQLITE_SCANSTAT_NVISIT,
                                         SQLITE_SCANSTAT_COMPLEX, &visited);
        (void)sqlite3_stmt_scanstatus_v2(contextPtr->stmt, i, SQLITE_SCANSTAT_NCYCLE,
                                         SQLITE_SCANSTAT_COMPLEX, &cycles);
        (void)sqlite3_stmt_scanstatus_v2(contextPtr->stmt, i, SQLITE_SCANSTAT_EST,
                                         SQLITE_SCANSTAT_COMPLEX, &estimate);
        (void)sqlite3_stmt_scanstatus_v2(contextPtr->stmt, i, SQLITE_SCANSTAT_NAME,
                                         SQLITE_SCANSTAT_COMPLEX, &name);
        (void)sqlite3_stmt_scanstatus_v2(contextPtr->stmt, i, SQLITE_SCANSTAT_EXPLAIN,
                                         SQLITE_SCANSTAT_COMPLEX, &explain);

        (void)snprintf(nameText, sizeof(nameText), "%.256s", name != NULL ? name : "");
        (void)snprintf(explainText, sizeof(explainText), "%.512s", explain != NULL ? explain : "");
        (void)snprintf(loopsText, sizeof(loopsText), "%lld", (long long)loops);
        (void)snprintf(visitedText, sizeof(visitedText), "%lld", (long long)visited);
        (void)snprintf(cyclesText, sizeof(cyclesText), "%lld", (long long)cycles);
        (void)snprintf(estimateText, sizeof(estimateText), "%.3g", estimate);
        Tcl_DStringInit(&item);
        Tcl_DStringAppendElement(&item, "name");
        Tcl_DStringAppendElement(&item, nameText);
        Tcl_DStringAppendElement(&item, "plan");
        Tcl_DStringAppendElement(&item, explainText);
        Tcl_DStringAppendElement(&item, "loops");
        Tcl_DStringAppendElement(&item, loopsText);
        Tcl_DStringAppendElement(&item, "rowsVisited");
        Tcl_DStringAppendElement(&item, visitedText);
        Tcl_DStringAppendElement(&item, "cycles");
        Tcl_DStringAppendElement(&item, cyclesText);
        Tcl_DStringAppendElement(&item, "estimatedRowsPerLoop");
        Tcl_DStringAppendElement(&item, estimateText);
        Tcl_DStringAppendElement(&scans, Tcl_DStringValue(&item));
        Tcl_DStringFree(&item);

        if (visited > 0 && totalVisited <= INT64_MAX - visited) {
            totalVisited += visited;
        }
        nodeCount++;
    }
    if (nodeCount == MaxScanStatusNodes) {
        sqlite3_int64 unused;

        truncated = sqlite3_stmt_scanstatus_v2(contextPtr->stmt, nodeCount,
                                                SQLITE_SCANSTAT_NLOOP,
                                                SQLITE_SCANSTAT_COMPLEX, &unused) == 0;
    }

    Ns_GetTime(&endTime);
    (void)Ns_DiffTime(&endTime, &contextPtr->scanStartedAt, &elapsed);
    Ns_Log(SqliteScanDebugSeverity,
           "nsdbsqlite: pool %s duration " NS_TIME_FMT
           " secs: query %016llx rowsReturned %lld rowsVisitedSum %lld scans {%s}%s",
           handle->poolname, (int64_t)elapsed.sec, elapsed.usec, fingerprint,
           (long long)((Connection *)handle->connection)->nrows, (long long)totalVisited,
           Tcl_DStringValue(&scans), truncated ? " truncated" : "");
    Tcl_DStringFree(&scans);
}
#endif

static Ns_ReturnCode
DbCancel(Ns_DbHandle *handle)
{
    Context *contextPtr = (Context *)handle->statement;
    int rc = SQLITE_OK;

    /* Detach the context even when finalization reports an execution error. */
    handle->statement = NULL;
    handle->fetchingRows = NS_FALSE;
    if (contextPtr != NULL) {
#ifdef SQLITE_ENABLE_STMT_SCANSTATUS
        if (contextPtr->scanStatus && !contextPtr->scanStatusLogged) {
            DbScanStatusLog(handle, contextPtr);
        }
#endif
        rc = sqlite3_finalize(contextPtr->stmt);
        ns_free(contextPtr);
    }
    if (rc != SQLITE_OK) {
        /* Keep the primary prepare/step diagnostic if already recorded. */
        if (Tcl_DStringLength(&handle->dsExceptionMsg) == 0) {
            DbError(handle, "finalizing SQL");
        }
        return NS_ERROR;
    }
    return NS_OK;
}


/* SQLite has no native stored procedures; procname is SQL for this shim. */
static Ns_ReturnCode
DbSpStart(Ns_DbHandle *handle, char *procname)
{
    Context *contextPtr;

    if (DbPrepare(handle, procname) != NS_OK) {
        return NS_ERROR;
    }
    contextPtr = (Context *)handle->statement;
    if (sqlite3_bind_parameter_count(contextPtr->stmt) != 0) {
        Ns_DbSetException(handle, "NSDB", "sp_start does not support SQL parameters");
        DbCancel(handle);
        return NS_ERROR;
    }
    contextPtr->spPending = NS_TRUE;
    return NS_OK;
}

static int
DbSpExec(Ns_DbHandle *handle)
{
    Context *contextPtr = (Context *)handle->statement;

    if (contextPtr == NULL || contextPtr->stmt == NULL || !contextPtr->spPending) {
        Ns_DbSetException(handle, "NSDB", "no prepared SQL statement waiting for sp_exec");
        return NS_ERROR;
    }
    /* Consume the pending execution even when stepping fails. */
    contextPtr->spPending = NS_FALSE;
    return DbExecutePrepared(handle);
}


/*
 *----------------------------------------------------------------------
 *
 * DbStats --
 *
 *      Implement the shared statistics vocabulary for ns_db stats.
 *
 * Results:
 *      TCL_OK with flat, available metrics and SQLite-specific data grouped
 *      under backend/sqlite, or TCL_ERROR for invalid handles/databases.
 *
 * Side effects:
 *      Read counters without resetting them or changing application state.
 *
 *----------------------------------------------------------------------
 */
#ifdef NS_DB_STATS_ABI
static int
DbStats(Tcl_Interp *interp, Ns_DbHandle *handle, const char *database)
{
    return DbStatsCollect(interp, handle, database, NS_FALSE);
}
#endif

/*
 *----------------------------------------------------------------------
 *
 * DbStatsCollect --
 *
 *      Sample once for either the shared nsdb format or the legacy SQLite
 *      format. Counter scope and units are explicit in the mapping below.
 *      Preserve ns_sqlite stats names, wrappers and unavailable sentinels.
 *
 * Results:
 *      TCL_OK with a dictionary, or TCL_ERROR. Generic unavailable metrics
 *      and empty groups are omitted; measured zero values remain present.
 *
 * Side effects:
 *      Read policy PRAGMAs and inspect WAL progress with CHECKPOINT_NOOP.
 *      Never reset counters, fetch rows, perform a checkpoint or clear errors.
 *
 *----------------------------------------------------------------------
 */
static int
DbStatsCollect(Tcl_Interp *interp, Ns_DbHandle *handle, const char *database, bool legacy)
{
    typedef enum {
        StatCurrent, StatPeakCounter, StatSlots, StatPredicate
    } StatValue;
    static const struct {
        const char *legacyName;
        const char *name;
        int         operation;
        bool        shared;
        StatValue   value;
    } connectionStats[] = {
        {"cacheUsedBytes",        "cacheUsedBytes",         SQLITE_DBSTATUS_CACHE_USED,        NS_TRUE,  StatCurrent},
        {"cacheUsedSharedBytes",  "cacheUsedSharedBytes",   SQLITE_DBSTATUS_CACHE_USED_SHARED, NS_FALSE, StatCurrent},
        {"cacheHits",             "cacheHits",              SQLITE_DBSTATUS_CACHE_HIT,         NS_TRUE,  StatCurrent},
        {"cacheMisses",           "cacheMisses",            SQLITE_DBSTATUS_CACHE_MISS,        NS_TRUE,  StatCurrent},
        {"cacheWrites",           "cacheWrittenPages",      SQLITE_DBSTATUS_CACHE_WRITE,       NS_FALSE, StatCurrent},
        {"cacheSpills",           "cacheSpilledPages",      SQLITE_DBSTATUS_CACHE_SPILL,       NS_FALSE, StatCurrent},
        {"schemaUsedBytes",       "schemaUsedBytes",        SQLITE_DBSTATUS_SCHEMA_USED,       NS_FALSE, StatCurrent},
        {"statementUsedBytes",    "statementsUsedBytes",    SQLITE_DBSTATUS_STMT_USED,         NS_FALSE, StatCurrent},
        {"deferredForeignKeys",   "hasUnresolvedForeignKeys", SQLITE_DBSTATUS_DEFERRED_FKS,      NS_FALSE, StatPredicate},
        {"lookasideUsed",         "lookasideUsedSlots",     SQLITE_DBSTATUS_LOOKASIDE_USED,    NS_FALSE, StatSlots},
        {"lookasideHits",         "lookasideHits",          SQLITE_DBSTATUS_LOOKASIDE_HIT,     NS_FALSE, StatPeakCounter},
        {"lookasideMissSize",     "lookasideSizeMisses",    SQLITE_DBSTATUS_LOOKASIDE_MISS_SIZE, NS_FALSE, StatPeakCounter},
        {"lookasideMissFull",     "lookasideFullMisses",    SQLITE_DBSTATUS_LOOKASIDE_MISS_FULL, NS_FALSE, StatPeakCounter},
        {"tempBufferSpillBytes",  "temporarySpillBytes",    SQLITE_DBSTATUS_TEMPBUF_SPILL,      NS_FALSE, StatCurrent}
    };
    static const struct {
        const char *legacyName;
        const char *name;
        int         operation;
        bool        shared;
    } statementStats[] = {
        {"fullscanSteps", "fullScanSteps",       SQLITE_STMTSTATUS_FULLSCAN_STEP, NS_FALSE},
        {"sorts",         "sortOperations",      SQLITE_STMTSTATUS_SORT,          NS_FALSE},
        {"autoindexRows", "automaticIndexRows",  SQLITE_STMTSTATUS_AUTOINDEX,     NS_FALSE},
        {"vmSteps",       "vmSteps",             SQLITE_STMTSTATUS_VM_STEP,       NS_FALSE},
        {"reprepares",    "recompilations",      SQLITE_STMTSTATUS_REPREPARE,     NS_FALSE},
        {"runs",          "executions",          SQLITE_STMTSTATUS_RUN,           NS_TRUE},
        {"memoryBytes",   "memoryUsedBytes",     SQLITE_STMTSTATUS_MEMUSED,       NS_TRUE}
    };
    Connection *connection = handle->connection;
    Context    *context = handle->statement;
    Tcl_Obj    *result, *counters, *statement, *policy, *wal;
    Tcl_Obj    *backend = NULL, *sqlite = NULL, *specific = NULL;
    int         logFrames = -1, checkpointedFrames = -1, rc;

    if (!handle->connected || connection == NULL) {
        Tcl_SetObjResult(interp, Tcl_NewStringObj("statistics require a connected database handle", TCL_INDEX_NONE));
#ifdef NS_DB_STATS_ABI
        Tcl_SetErrorCode(interp, "NSDB", "STATS", "DISCONNECTED", (char *)0L);
#endif
        return TCL_ERROR;
    }
    if (database == NULL) {
        database = "main";
    }
    if (*database == '\0' || sqlite3_db_readonly(connection->db, database) < 0) {
        Tcl_SetObjResult(interp, Tcl_ObjPrintf("unknown SQLite database \"%s\"", database));
        return TCL_ERROR;
    }
    result = Tcl_NewDictObj();
    counters = Tcl_NewDictObj();
    policy = Tcl_NewDictObj();
    Tcl_DictObjPut(NULL, result, NEW_LITERAL_OBJ("connection"), counters);
    if (legacy) {
        Tcl_DictObjPut(NULL, result, NEW_LITERAL_OBJ("policy"), policy);
#ifdef NS_DB_STATS_ABI
        /* Retain the additive metadata already supplied by the former alias. */
        Tcl_DictObjPut(NULL, result, NEW_LITERAL_OBJ("driver"), NEW_LITERAL_OBJ("sqlite"));
        Tcl_DictObjPut(NULL, result, NEW_LITERAL_OBJ("supported"), Tcl_NewBooleanObj(NS_TRUE));
#endif
    } else {
        backend = Tcl_NewDictObj();
        sqlite = Tcl_NewDictObj();
        specific = Tcl_NewDictObj();
        Tcl_DictObjPut(NULL, result, NEW_LITERAL_OBJ("backend"), backend);
        Tcl_DictObjPut(NULL, backend, NEW_LITERAL_OBJ("sqlite"), sqlite);
        Tcl_DictObjPut(NULL, sqlite, NEW_LITERAL_OBJ("connection"), specific);
        Tcl_DictObjPut(NULL, sqlite, NEW_LITERAL_OBJ("policy"), policy);
    }
#ifdef SQLITE_ENABLE_STMT_SCANSTATUS
    {
        int enabled = 0;
        int rc = sqlite3_db_config(connection->db, SQLITE_DBCONFIG_STMT_SCANSTATUS, -1, &enabled);

        Tcl_DictObjPut(NULL, policy, NEW_LITERAL_OBJ("statementScanStatusSupported"),
                       Tcl_NewBooleanObj(NS_TRUE));
        Tcl_DictObjPut(NULL, policy, NEW_LITERAL_OBJ("statementScanStatus"),
                       Tcl_NewBooleanObj(rc == SQLITE_OK && enabled != 0));
    }
#else
    Tcl_DictObjPut(NULL, policy, NEW_LITERAL_OBJ("statementScanStatusSupported"),
                   Tcl_NewBooleanObj(NS_FALSE));
    Tcl_DictObjPut(NULL, policy, NEW_LITERAL_OBJ("statementScanStatus"),
                   Tcl_NewBooleanObj(NS_FALSE));
#endif
    for (size_t i = 0; i < PolicyCount; i++) {
        sqlite3_int64 value;

        if (DbPoolPolicyValue(connection->db, (PolicyIndex)i, &value) == SQLITE_OK) {
            const char *key = i == PolicyCache ? "cacheSize" : policySpecs[i].key;
            Tcl_Obj    *obj;

            if (policySpecs[i].names != NULL) {
                obj = Tcl_NewStringObj(policySpecs[i].names[(size_t)value], TCL_INDEX_NONE);
            } else {
                obj = Tcl_NewWideIntObj((Tcl_WideInt)value);
            }
            Tcl_DictObjPut(NULL, policy, Tcl_NewStringObj(key, TCL_INDEX_NONE), obj);
            if (i == PolicySynchronous) {
                Tcl_DictObjPut(NULL, policy, NEW_LITERAL_OBJ("synchronousValue"), Tcl_NewWideIntObj((Tcl_WideInt)value));
            }
        }
    }
    for (size_t i = 0; i < sizeof(connectionStats) / sizeof(connectionStats[0]); i++) {
        sqlite3_int64 current = 0, highwater = 0;

        rc = sqlite3_db_status64(connection->db, connectionStats[i].operation, &current, &highwater, 0);
        if (legacy) {
            Tcl_Obj *counter = Tcl_NewDictObj();

            Tcl_DictObjPut(NULL, counter, NEW_LITERAL_OBJ("available"), Tcl_NewBooleanObj(rc == SQLITE_OK));
            if (rc == SQLITE_OK) {
                Tcl_DictObjPut(NULL, counter, NEW_LITERAL_OBJ("current"), Tcl_NewWideIntObj((Tcl_WideInt)current));
                Tcl_DictObjPut(NULL, counter, NEW_LITERAL_OBJ("highwater"), Tcl_NewWideIntObj((Tcl_WideInt)highwater));
            }
            Tcl_DictObjPut(NULL, counters, Tcl_NewStringObj(connectionStats[i].legacyName, TCL_INDEX_NONE), counter);
        } else if (rc == SQLITE_OK) {
            Tcl_Obj *target = connectionStats[i].shared ? counters : specific;
            Tcl_Obj *value;

            if (connectionStats[i].value == StatPeakCounter) {
                current = highwater;
            }
            value = connectionStats[i].value == StatPredicate
                ? Tcl_NewBooleanObj(current != 0) : Tcl_NewWideIntObj((Tcl_WideInt)current);
            Tcl_DictObjPut(NULL, target, Tcl_NewStringObj(connectionStats[i].name, TCL_INDEX_NONE), value);
            if (connectionStats[i].value == StatSlots) {
                Tcl_Obj *peak = Tcl_NewDictObj(), *peakBackend = Tcl_NewDictObj();
                Tcl_Obj *peakSqlite = Tcl_NewDictObj(), *peakConnection = Tcl_NewDictObj();

                Tcl_DictObjPut(NULL, peakConnection, NEW_LITERAL_OBJ("lookasideUsedSlots"), Tcl_NewWideIntObj((Tcl_WideInt)highwater));
                Tcl_DictObjPut(NULL, peakSqlite, NEW_LITERAL_OBJ("connection"), peakConnection);
                Tcl_DictObjPut(NULL, peakBackend, NEW_LITERAL_OBJ("sqlite"), peakSqlite);
                Tcl_DictObjPut(NULL, peak, NEW_LITERAL_OBJ("backend"), peakBackend);
                Tcl_DictObjPut(NULL, result, NEW_LITERAL_OBJ("highwater"), peak);
            }
        }
    }
    if (legacy || (context != NULL && context->stmt != NULL)) {
        statement = Tcl_NewDictObj();
        Tcl_DictObjPut(NULL, result, NEW_LITERAL_OBJ("statement"), statement);
        if (legacy) {
            Tcl_DictObjPut(NULL, statement, NEW_LITERAL_OBJ("available"),
                           Tcl_NewBooleanObj(context != NULL && context->stmt != NULL));
        }
        if (context != NULL && context->stmt != NULL) {
            Tcl_Obj *engineStatement = NULL;

            if (!legacy) {
                engineStatement = Tcl_NewDictObj();
                Tcl_DictObjPut(NULL, sqlite, NEW_LITERAL_OBJ("statement"), engineStatement);
                Tcl_DictObjPut(NULL, statement, NEW_LITERAL_OBJ("rowsReturned"),
                               Tcl_NewWideIntObj(context->ncolumns > 0 ? (Tcl_WideInt)connection->nrows : 0));
            }
            for (size_t i = 0; i < sizeof(statementStats) / sizeof(statementStats[0]); i++) {
                int value = sqlite3_stmt_status(context->stmt, statementStats[i].operation, 0);
                Tcl_Obj *target = legacy || statementStats[i].shared ? statement : engineStatement;
                const char *name = legacy ? statementStats[i].legacyName : statementStats[i].name;

                Tcl_DictObjPut(NULL, target, Tcl_NewStringObj(name, TCL_INDEX_NONE), Tcl_NewWideIntObj((Tcl_WideInt)value));
            }
        }
    }
    rc = sqlite3_wal_checkpoint_v2(connection->db, database, SQLITE_CHECKPOINT_NOOP, &logFrames, &checkpointedFrames);
    if (legacy || rc != SQLITE_OK || (logFrames >= 0 && checkpointedFrames >= 0)) {
        wal = Tcl_NewDictObj();
        Tcl_DictObjPut(NULL, legacy ? result : sqlite, NEW_LITERAL_OBJ("wal"), wal);
        Tcl_DictObjPut(NULL, wal, NEW_LITERAL_OBJ("database"), Tcl_NewStringObj(database, TCL_INDEX_NONE));
        if (legacy || rc != SQLITE_OK) {
            Tcl_DictObjPut(NULL, wal, NEW_LITERAL_OBJ("resultCode"), Tcl_NewIntObj(rc));
        }
        if (legacy) {
            Tcl_DictObjPut(NULL, wal, NEW_LITERAL_OBJ("available"),
                           Tcl_NewBooleanObj(rc == SQLITE_OK && logFrames >= 0 && checkpointedFrames >= 0));
        } else if (rc != SQLITE_OK) {
            Tcl_DictObjPut(NULL, wal, NEW_LITERAL_OBJ("reason"), Tcl_NewStringObj(sqlite3_errstr(rc), TCL_INDEX_NONE));
        }
        if (legacy || (rc == SQLITE_OK && logFrames >= 0 && checkpointedFrames >= 0)) {
            Tcl_DictObjPut(NULL, wal, NEW_LITERAL_OBJ("logFrames"), Tcl_NewIntObj(logFrames));
            Tcl_DictObjPut(NULL, wal, NEW_LITERAL_OBJ("checkpointedFrames"), Tcl_NewIntObj(checkpointedFrames));
        }
    }
    if (!legacy) {
        const struct {
            Tcl_Obj    *parent;
            Tcl_Obj    *child;
            const char *name;
        } groups[] = {
            {result, counters, "connection"},
            {sqlite, specific, "connection"},
            {sqlite, policy, "policy"},
            {result, sqlite, "backend"}
        };

        /* Do not create empty capability placeholders in the shared format. */
        for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
            TCL_SIZE_T count;

            Tcl_DictObjSize(NULL, groups[i].child, &count);
            if (count == 0) {
                Tcl_Obj *key = Tcl_NewStringObj(groups[i].name, TCL_INDEX_NONE);

                Tcl_IncrRefCount(key);
                Tcl_DictObjRemove(NULL, groups[i].parent, key);
                Tcl_DecrRefCount(key);
            }
        }
    }
    Tcl_SetObjResult(interp, result);
    return TCL_OK;
}


/*
 *----------------------------------------------------------------------
 *
 * DbObjCmd --
 *
 *	Implement the ns_sqlite command.
 *
 * Results:
 *	Standard Tcl result.
 *
 * Side effects:
 *	Depends on command.
 *
 *----------------------------------------------------------------------
 */
static int
DbObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const objv[])
{
    Ns_DbHandle         *handle;
    static const char *const opts[] = {
        "rows_affected", "version", "stats", NULL
    };
    enum {
        IRowsAffectedIdx, IVersionIdx, IStatsIdx
    } opt;

    if (objc < 3) {
        Tcl_WrongNumArgs(interp, 1, objv, "option handle");
        return TCL_ERROR;
    }

    if (Tcl_GetIndexFromObj(interp, objv[1], opts, "option", 1, (int *) &opt) != TCL_OK) {
        return TCL_ERROR;
    }

    if (Ns_TclDbGetHandle(interp, Tcl_GetString(objv[2]), &handle) != TCL_OK) {
        return TCL_ERROR;
    }

    assert(handle != NULL);
    /* Validate the driver before interpreting its private connection data. */
    if (!STREQ(Ns_DbDriverName(handle), DbName())) {
        Tcl_AppendResult(interp, "handle \"", Tcl_GetString(objv[2]),
                         "\" is not of type \"", DbName(), "\"", NULL);
        return TCL_ERROR;
    }

    if (opt == IStatsIdx) {
        const char *database = NULL;
        Ns_ObjvSpec options[] = {
            {"-database", Ns_ObjvString, &database, NULL},
            {NULL, NULL, NULL, NULL}
        };

        if (Ns_ParseObjv(options, NULL, interp, 3, objc, objv) != NS_OK) {
            return TCL_ERROR;
        }
        return DbStatsCollect(interp, handle, database, NS_TRUE);
    }

    /* Existing subcommands accept only the validated handle. */
    if (Ns_ParseObjv(NULL, NULL, interp, 3, objc, objv) != NS_OK) {
        return TCL_ERROR;
    }

    switch (opt) {
    case IRowsAffectedIdx:
        Tcl_SetObjResult(interp,
                         Tcl_NewWideIntObj((Tcl_WideInt)((Connection *)handle->connection)->affected));
        break;

    case IStatsIdx:
        /* Handled above, after driver validation and option parsing. */
        break;

    case IVersionIdx:
        Tcl_SetObjResult(interp, Tcl_NewStringObj(sqlite3_libversion(), TCL_INDEX_NONE));
        break;
    }
    return TCL_OK;
}

/*
 * Local Variables:
 * mode: c
 * c-basic-offset: 4
 * fill-column: 78
 * indent-tabs-mode: nil
 * End:
 */
