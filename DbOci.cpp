//
// DbOci.cpp - real Oracle access through the OCI C API.
// Requires the Oracle Instant Client + its SDK (for <oci.h> and the import lib).
//
// This is the part most likely to need iteration on your machine: if a call
// fails, ociError() returns Oracle's own message (ORA-xxxxx) so you can debug.
//
#include "Db.h"
#include <oci.h>
#include <cctype>
#include <cstdlib>
#include <string>
#include <vector>

// Per-connection OCI handles (the PIMPL declared in Db.h).
struct Impl {
    OCIEnv    *env = nullptr;
    OCIError  *err = nullptr;
    OCISvcCtx *svc = nullptr;
};

std::string ConnectionInfo::connectString() const
{
    // Connect by the TNS alias whenever one is supplied -- this covers a cloud
    // wallet, a plain tnsnames.ora folder, and a system TNS_ADMIN, all the same
    // way. With no alias we fall back to EZCONNECT (host:port/service).
    if (usesTns())
        return tnsName;
    return host + ":" + std::to_string(port) + "/" + service;
}

static std::string ociError(OCIError *err)
{
    if (!err) return "Unknown OCI error.";
    text buf[1024] = {0};
    sb4  code = 0;
    OCIErrorGet(err, 1, nullptr, &code, buf, sizeof(buf), OCI_HTYPE_ERROR);
    return std::string(reinterpret_cast<char *>(buf));
}

Db::Db()  { m_impl = new Impl(); }
Db::~Db() { disconnect(); delete m_impl; }

bool Db::connect(const ConnectionInfo &info)
{
    disconnect();
    m_impl = m_impl ? m_impl : new Impl();
    Impl *p = m_impl;

    // Point OCI at the folder that holds tnsnames.ora / sqlnet.ora (and, for a
    // cloud connection, cwallet.sso). This is the same for a wallet folder and a
    // plain tnsnames.ora folder. If no folder is given we leave TNS_ADMIN alone
    // so a system/default tnsnames.ora can still resolve the alias.
    if (!info.walletDir.empty())
        _putenv_s("TNS_ADMIN", info.walletDir.c_str());

    // OCI_THREADED: required so a second connection can be used from a background
    // worker thread (e.g. background export) without corrupting OCI's internal state.
    if (OCIEnvCreate(&p->env, OCI_THREADED, nullptr, nullptr, nullptr,
                     nullptr, 0, nullptr) != OCI_SUCCESS) {
        m_lastError = "OCIEnvCreate failed.";
        return false;
    }
    OCIHandleAlloc(p->env, reinterpret_cast<void **>(&p->err),
                   OCI_HTYPE_ERROR, 0, nullptr);

    const std::string conn = info.connectString();
    sword rc = OCILogon2(p->env, p->err, &p->svc,
        reinterpret_cast<const OraText *>(info.user.c_str()),     (ub4)info.user.size(),
        reinterpret_cast<const OraText *>(info.password.c_str()), (ub4)info.password.size(),
        reinterpret_cast<const OraText *>(conn.c_str()),          (ub4)conn.size(),
        OCI_DEFAULT);

    if (rc != OCI_SUCCESS && rc != OCI_SUCCESS_WITH_INFO) {
        m_lastError = ociError(p->err);
        return false;
    }
    m_connected = true;
    m_lastError.clear();
    return true;
}

void Db::disconnect()
{
    Impl *p = m_impl;
    if (p) {
        if (p->svc) { OCILogoff(p->svc, p->err); p->svc = nullptr; }
        if (p->err) { OCIHandleFree(p->err, OCI_HTYPE_ERROR); p->err = nullptr; }
        if (p->env) { OCIHandleFree(p->env, OCI_HTYPE_ENV);   p->env = nullptr; }
    }
    m_connected = false;
}

// True if the SQL text starts a PL/SQL block (so we must keep the trailing ';').
static bool isPlsqlStart(const std::string &s)
{
    size_t i = 0, n = s.size();
    auto skipWs = [&]() {
        for (;;) {
            while (i < n && std::isspace((unsigned char)s[i])) i++;
            if (i + 1 < n && s[i] == '-' && s[i + 1] == '-') {
                while (i < n && s[i] != '\n') i++; continue;
            }
            if (i + 1 < n && s[i] == '/' && s[i + 1] == '*') {
                i += 2; while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
                i += 2; continue;
            }
            break;
        }
    };
    auto word = [&]() {
        std::string w;
        while (i < n && (std::isalnum((unsigned char)s[i]) || s[i] == '_'))
            w += (char)std::toupper((unsigned char)s[i++]);
        return w;
    };
    skipWs(); std::string w1 = word();
    if (w1 == "DECLARE" || w1 == "BEGIN") return true;
    if (w1 == "CREATE") {
        skipWs(); std::string w2 = word();
        if (w2 == "OR") { skipWs(); word(); skipWs(); w2 = word(); }
        if (w2 == "PROCEDURE" || w2 == "FUNCTION" || w2 == "PACKAGE" ||
            w2 == "TRIGGER"   || w2 == "TYPE")
            return true;
    }
    return false;
}

QueryResult Db::execute(const std::string &sqlIn, int maxRows)
{
    QueryResult r;
    Impl *p = m_impl;
    if (!m_connected || !p) { r.message = "Not connected."; return r; }

    std::string sql = sqlIn;
    // Trim trailing whitespace always; trim a trailing ';' only for plain SQL
    // (PL/SQL blocks need their final "END;" intact, or you get PLS-00103).
    while (!sql.empty() && std::isspace((unsigned char)sql.back())) sql.pop_back();
    if (!isPlsqlStart(sql)) {
        while (!sql.empty() &&
               (sql.back() == ';' || std::isspace((unsigned char)sql.back())))
            sql.pop_back();
    }
    if (sql.empty()) { r.message = "Empty statement."; return r; }

    OCIStmt *stmt = nullptr;
    OCIHandleAlloc(p->env, reinterpret_cast<void **>(&stmt),
                   OCI_HTYPE_STMT, 0, nullptr);

    if (OCIStmtPrepare(stmt, p->err,
                       reinterpret_cast<const OraText *>(sql.c_str()), (ub4)sql.size(),
                       OCI_NTV_SYNTAX, OCI_DEFAULT) != OCI_SUCCESS) {
        r.message = ociError(p->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return r;
    }

    ub2 stmtType = 0;
    OCIAttrGet(stmt, OCI_HTYPE_STMT, &stmtType, nullptr,
               OCI_ATTR_STMT_TYPE, p->err);
    const bool isSelect = (stmtType == OCI_STMT_SELECT);

    ub4 execMode = (!isSelect && m_autoCommit) ? OCI_COMMIT_ON_SUCCESS : OCI_DEFAULT;
    sword rc = OCIStmtExecute(p->svc, stmt, p->err,
                              isSelect ? 0 : 1, 0, nullptr, nullptr, execMode);
    if (rc != OCI_SUCCESS && rc != OCI_SUCCESS_WITH_INFO) {
        r.message = ociError(p->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return r;
    }

    if (!isSelect) {
        ub4 affected = 0;
        OCIAttrGet(stmt, OCI_HTYPE_STMT, &affected, nullptr,
                   OCI_ATTR_ROW_COUNT, p->err);
        r.ok = true;
        r.isSelect = false;
        r.rowsAffected = (int)affected;
        r.message = "Statement executed. " + std::to_string(affected) +
                    " row(s) affected.";
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return r;
    }

    // ---- SELECT: discover columns (names + types), then fetch ----
    ub4 ncols = 0;
    OCIAttrGet(stmt, OCI_HTYPE_STMT, &ncols, nullptr,
               OCI_ATTR_PARAM_COUNT, p->err);

    std::vector<ub2> coltype(ncols, 0);
    r.colKind.assign(ncols, 0);
    bool hasLob = false;
    for (ub4 i = 0; i < ncols; ++i) {
        OCIParam *col = nullptr;
        OCIParamGet(stmt, OCI_HTYPE_STMT, p->err,
                    reinterpret_cast<void **>(&col), i + 1);
        text *namePtr = nullptr; ub4 nameLen = 0;
        OCIAttrGet(col, OCI_DTYPE_PARAM, &namePtr, &nameLen,
                   OCI_ATTR_NAME, p->err);
        r.columns.emplace_back(reinterpret_cast<char *>(namePtr), nameLen);
        ub2 dt = 0;
        OCIAttrGet(col, OCI_DTYPE_PARAM, &dt, nullptr,
                   OCI_ATTR_DATA_TYPE, p->err);
        coltype[i] = dt;
        if (dt == SQLT_BLOB) r.colKind[i] = 2;
        else if (dt == SQLT_CLOB) r.colKind[i] = 1;
        if (dt == SQLT_BLOB || dt == SQLT_CLOB) hasLob = true;
    }

    // ============================================================
    // FAST PATH (no LOB columns): identical to the original, proven
    // code - every ordinary query takes exactly this path.
    // ============================================================
    if (!hasLob) {
        const ub4 COLW = 512;
        std::vector<std::vector<char>> buffers(ncols, std::vector<char>(COLW));
        std::vector<sb2> indicators(ncols, 0);
        std::vector<ub2> lengths(ncols, 0);
        std::vector<OCIDefine *> defines(ncols, nullptr);

        for (ub4 i = 0; i < ncols; ++i)
            OCIDefineByPos(stmt, &defines[i], p->err, i + 1,
                           buffers[i].data(), COLW, SQLT_STR,
                           &indicators[i], &lengths[i], nullptr, OCI_DEFAULT);

        const int MAXROWS = (maxRows > 0) ? maxRows : 1000000;
        int count = 0;
        OCIRowid *rid = nullptr;
        OCIDescriptorAlloc(p->env, reinterpret_cast<void **>(&rid), OCI_DTYPE_ROWID, 0, nullptr);
        while (count < MAXROWS) {
            sword fr = OCIStmtFetch2(stmt, p->err, 1, OCI_FETCH_NEXT, 0, OCI_DEFAULT);
            if (fr == OCI_NO_DATA) break;
            if (fr != OCI_SUCCESS && fr != OCI_SUCCESS_WITH_INFO) {
                r.message = ociError(p->err); break;
            }
            std::vector<std::string> row;
            row.reserve(ncols);
            for (ub4 i = 0; i < ncols; ++i)
                row.emplace_back(indicators[i] == -1 ? "(null)" : buffers[i].data());
            r.rows.push_back(std::move(row));
            // capture this row's ROWID (works for single-table selects)
            std::string rs;
            if (rid && OCIAttrGet(stmt, OCI_HTYPE_STMT, rid, nullptr,
                                  OCI_ATTR_ROWID, p->err) == OCI_SUCCESS) {
                char rbuf[64]; ub2 rlen = sizeof(rbuf);
                if (OCIRowidToChar(rid, reinterpret_cast<OraText *>(rbuf), &rlen, p->err) == OCI_SUCCESS)
                    rs.assign(rbuf, rlen);
            }
            r.rowids.push_back(rs);
            ++count;
        }
        if (maxRows > 0 && count >= MAXROWS) {       // a row exists beyond the cap?
            sword more = OCIStmtFetch2(stmt, p->err, 1, OCI_FETCH_NEXT, 0, OCI_DEFAULT);
            if (more == OCI_SUCCESS || more == OCI_SUCCESS_WITH_INFO) r.truncated = true;
        }
        if (rid) OCIDescriptorFree(rid, OCI_DTYPE_ROWID);
        r.ok = true; r.isSelect = true;
        if (r.message.empty()) r.message = std::to_string(r.rows.size()) + " row(s).";
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return r;
    }

    // ============================================================
    // LOB PATH (only when a BLOB/CLOB column is present).
    // Normal columns: SQLT_STR as usual. LOB columns: locator + OCILobRead.
    // ============================================================
    const ub4 COLW = 512;
    std::vector<std::vector<char>> buffers(ncols, std::vector<char>(COLW));
    std::vector<sb2> indicators(ncols, 0);
    std::vector<ub2> lengths(ncols, 0);
    std::vector<OCIDefine *> defines(ncols, nullptr);
    std::vector<OCILobLocator *> locs(ncols, nullptr);

    for (ub4 i = 0; i < ncols; ++i) {
        if (coltype[i] == SQLT_BLOB || coltype[i] == SQLT_CLOB) {
            OCIDescriptorAlloc(p->env, reinterpret_cast<void **>(&locs[i]),
                               OCI_DTYPE_LOB, 0, nullptr);
            OCIDefineByPos(stmt, &defines[i], p->err, i + 1,
                           &locs[i], 0, coltype[i],
                           &indicators[i], nullptr, nullptr, OCI_DEFAULT);
        } else {
            OCIDefineByPos(stmt, &defines[i], p->err, i + 1,
                           buffers[i].data(), COLW, SQLT_STR,
                           &indicators[i], &lengths[i], nullptr, OCI_DEFAULT);
        }
    }

    const ub4 LOB_CAP = 25u * 1024u * 1024u;   // read up to 25 MB per LOB
    const int MAXROWS = (maxRows > 0) ? maxRows : 1000000;
    int count = 0;
    OCIRowid *rid = nullptr;
    OCIDescriptorAlloc(p->env, reinterpret_cast<void **>(&rid), OCI_DTYPE_ROWID, 0, nullptr);
    while (count < MAXROWS) {
        sword fr = OCIStmtFetch2(stmt, p->err, 1, OCI_FETCH_NEXT, 0, OCI_DEFAULT);
        if (fr == OCI_NO_DATA) break;
        if (fr != OCI_SUCCESS && fr != OCI_SUCCESS_WITH_INFO) {
            r.message = ociError(p->err); break;
        }
        std::vector<std::string> row;
        row.reserve(ncols);
        for (ub4 i = 0; i < ncols; ++i) {
            if (indicators[i] == -1) { row.emplace_back("(null)"); continue; }

            if (coltype[i] == SQLT_CLOB) {
                ub4 lenChars = 0;
                OCILobGetLength(p->svc, p->err, locs[i], &lenChars);
                ub4 cap = lenChars; if (cap > 65535) cap = 65535;   // display cap
                std::vector<char> tbuf(cap + 1, 0);
                ub4 amt = cap;
                if (cap > 0)
                    OCILobRead(p->svc, p->err, locs[i], &amt, 1,
                               tbuf.data(), cap, nullptr, nullptr, 0, SQLCS_IMPLICIT);
                tbuf[amt < tbuf.size() ? amt : tbuf.size() - 1] = 0;
                std::string s(tbuf.data());
                if (lenChars > 65535) s += " ...[truncated]";
                row.emplace_back(std::move(s));
            }
            else if (coltype[i] == SQLT_BLOB) {
                ub4 lenBytes = 0;
                OCILobGetLength(p->svc, p->err, locs[i], &lenBytes);
                ub4 cap = lenBytes; if (cap > LOB_CAP) cap = LOB_CAP;
                std::vector<unsigned char> bytes(cap);
                if (cap > 0) {
                    ub4 amt = cap;
                    OCILobRead(p->svc, p->err, locs[i], &amt, 1,
                               bytes.data(), cap, nullptr, nullptr, 0, 0);
                    if (amt < cap) bytes.resize(amt);
                }
                long long key = (long long)count * 100000 + (long long)i;
                r.blobCells[key] = std::move(bytes);
                row.emplace_back("[BLOB " + std::to_string(lenBytes) + " bytes]");
            }
            else {
                row.emplace_back(buffers[i].data());
            }
        }
        r.rows.push_back(std::move(row));
        std::string rs;
        if (rid && OCIAttrGet(stmt, OCI_HTYPE_STMT, rid, nullptr,
                              OCI_ATTR_ROWID, p->err) == OCI_SUCCESS) {
            char rbuf[64]; ub2 rlen = sizeof(rbuf);
            if (OCIRowidToChar(rid, reinterpret_cast<OraText *>(rbuf), &rlen, p->err) == OCI_SUCCESS)
                rs.assign(rbuf, rlen);
        }
        r.rowids.push_back(rs);
        ++count;
    }
    if (maxRows > 0 && count >= MAXROWS) {       // a row exists beyond the cap?
        sword more = OCIStmtFetch2(stmt, p->err, 1, OCI_FETCH_NEXT, 0, OCI_DEFAULT);
        if (more == OCI_SUCCESS || more == OCI_SUCCESS_WITH_INFO) r.truncated = true;
    }

    for (ub4 i = 0; i < ncols; ++i)
        if (locs[i]) OCIDescriptorFree(locs[i], OCI_DTYPE_LOB);
    if (rid) OCIDescriptorFree(rid, OCI_DTYPE_ROWID);

    r.ok = true; r.isSelect = true;
    if (r.message.empty()) r.message = std::to_string(r.rows.size()) + " row(s).";
    OCIHandleFree(stmt, OCI_HTYPE_STMT);
    return r;
}

// Fetch the full DDL/source of an object via DBMS_METADATA.GET_DDL.
// metaType is the DBMS_METADATA type: TABLE, VIEW, PROCEDURE, FUNCTION,
// PACKAGE, PACKAGE_BODY, TRIGGER, SEQUENCE.
std::string Db::getDdl(const std::string &metaType, const std::string &name)
{
    Impl *p = m_impl;
    if (!m_connected || !p) { m_lastError = "Not connected."; return ""; }

    auto esc = [](const std::string &s) {
        std::string o;
        for (char c : s) { o += c; if (c == '\'') o += '\''; }
        return o;
    };
    std::string sql = "SELECT DBMS_METADATA.GET_DDL('" + esc(metaType) +
                      "','" + esc(name) + "') FROM DUAL";

    OCIStmt *stmt = nullptr;
    OCIHandleAlloc(p->env, reinterpret_cast<void **>(&stmt),
                   OCI_HTYPE_STMT, 0, nullptr);
    if (OCIStmtPrepare(stmt, p->err,
                       reinterpret_cast<const OraText *>(sql.c_str()), (ub4)sql.size(),
                       OCI_NTV_SYNTAX, OCI_DEFAULT) != OCI_SUCCESS) {
        m_lastError = ociError(p->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return "";
    }
    if (OCIStmtExecute(p->svc, stmt, p->err, 0, 0, nullptr, nullptr,
                       OCI_DEFAULT) != OCI_SUCCESS) {
        m_lastError = ociError(p->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return "";
    }

    const ub4 CAP = 2000000;                 // up to ~2 MB of DDL text
    std::vector<char> buf(CAP);
    sb2 ind = 0; ub2 len = 0; OCIDefine *def = nullptr;
    OCIDefineByPos(stmt, &def, p->err, 1, buf.data(), CAP, SQLT_STR,
                   &ind, &len, nullptr, OCI_DEFAULT);

    std::string out;
    sword fr = OCIStmtFetch2(stmt, p->err, 1, OCI_FETCH_NEXT, 0, OCI_DEFAULT);
    if (fr == OCI_SUCCESS || fr == OCI_SUCCESS_WITH_INFO) {
        if (ind != -1) out = buf.data();
    } else if (fr != OCI_NO_DATA) {
        m_lastError = ociError(p->err);
    }
    OCIHandleFree(stmt, OCI_HTYPE_STMT);
    return out;
}

std::vector<std::string> Db::listObjects(const std::string &type)
{
    std::vector<std::string> out;
    if (!m_connected) return out;

    std::string sql;
    if      (type == "TABLE")     sql = "SELECT table_name FROM user_tables ORDER BY table_name";
    else if (type == "VIEW")      sql = "SELECT view_name FROM user_views ORDER BY view_name";
    else if (type == "PROCEDURE") sql = "SELECT object_name FROM user_objects WHERE object_type='PROCEDURE' ORDER BY object_name";
    else if (type == "FUNCTION")  sql = "SELECT object_name FROM user_objects WHERE object_type='FUNCTION' ORDER BY object_name";
    else if (type == "PACKAGE")   sql = "SELECT object_name FROM user_objects WHERE object_type='PACKAGE' ORDER BY object_name";
    else if (type == "SEQUENCE")  sql = "SELECT sequence_name FROM user_sequences ORDER BY sequence_name";
    else if (type == "TRIGGER")   sql = "SELECT trigger_name FROM user_triggers ORDER BY trigger_name";
    else return out;

    QueryResult r = execute(sql);
    for (auto &row : r.rows)
        if (!row.empty()) out.push_back(row[0]);
    return out;
}

// Drain the session's DBMS_OUTPUT buffer in one round-trip. Returns the
// accumulated lines (newline-separated), or "" if nothing/disabled.
std::string Db::fetchDbmsOutput()
{
    Impl *p = m_impl;
    if (!m_connected || !p) return "";

    std::string blk =
        "DECLARE l_line VARCHAR2(32767); l_status INTEGER; l_all VARCHAR2(32767);"
        " BEGIN LOOP DBMS_OUTPUT.GET_LINE(l_line, l_status);"
        " EXIT WHEN l_status != 0;"
        " l_all := l_all || l_line || CHR(10);"
        " EXIT WHEN LENGTH(l_all) > 32000; END LOOP; :out := l_all; END;";

    OCIStmt *stmt = nullptr;
    OCIHandleAlloc(p->env, reinterpret_cast<void **>(&stmt),
                   OCI_HTYPE_STMT, 0, nullptr);
    if (OCIStmtPrepare(stmt, p->err,
                       reinterpret_cast<const OraText *>(blk.c_str()), (ub4)blk.size(),
                       OCI_NTV_SYNTAX, OCI_DEFAULT) != OCI_SUCCESS) {
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return "";
    }

    std::vector<char> buf(32768, 0);
    sb2 ind = 0;
    OCIBind *bnd = nullptr;
    OCIBindByName(stmt, &bnd, p->err,
                  reinterpret_cast<const OraText *>(":out"), (sb4)4,
                  buf.data(), (sb4)buf.size(), SQLT_STR,
                  &ind, nullptr, nullptr, 0, nullptr, OCI_DEFAULT);

    sword rc = OCIStmtExecute(p->svc, stmt, p->err, 1, 0, nullptr, nullptr, OCI_DEFAULT);
    std::string out;
    if (rc == OCI_SUCCESS || rc == OCI_SUCCESS_WITH_INFO) {
        if (ind != -1) out = buf.data();
    }
    OCIHandleFree(stmt, OCI_HTYPE_STMT);
    return out;
}

// Run an INSERT/UPDATE that binds one BLOB via the :img placeholder.
// Writes the bytes into a temporary BLOB locator (OCILobWrite) and binds that.
// This stores an image of ANY size; the old LONG RAW (SQLT_LBI) bind only
// worked for tiny images and failed/truncated for real photos.
bool Db::execWithBlob(const std::string &sql, const std::vector<unsigned char> &bytes)
{
    Impl *p = m_impl;
    if (!m_connected || !p) { m_lastError = "Not connected."; return false; }
    if (bytes.empty())      { m_lastError = "No image data."; return false; }

    OCIStmt *stmt = nullptr;
    OCIHandleAlloc(p->env, reinterpret_cast<void **>(&stmt), OCI_HTYPE_STMT, 0, nullptr);
    if (OCIStmtPrepare(stmt, p->err,
                       reinterpret_cast<const OraText *>(sql.c_str()), (ub4)sql.size(),
                       OCI_NTV_SYNTAX, OCI_DEFAULT) != OCI_SUCCESS) {
        m_lastError = ociError(p->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return false;
    }

    OCILobLocator *lob = nullptr;
    OCIDescriptorAlloc(p->env, reinterpret_cast<void **>(&lob), OCI_DTYPE_LOB, 0, nullptr);
    if (OCILobCreateTemporary(p->svc, p->err, lob, 0, SQLCS_IMPLICIT,
                              OCI_TEMP_BLOB, FALSE, OCI_DURATION_SESSION) != OCI_SUCCESS) {
        m_lastError = ociError(p->err);
        if (lob) OCIDescriptorFree(lob, OCI_DTYPE_LOB);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return false;
    }
    ub4 amt = (ub4)bytes.size();
    sword wr = OCILobWrite(p->svc, p->err, lob, &amt, 1,
                           const_cast<unsigned char *>(bytes.data()), (ub4)bytes.size(),
                           OCI_ONE_PIECE, nullptr, nullptr, 0, SQLCS_IMPLICIT);
    if (wr != OCI_SUCCESS && wr != OCI_SUCCESS_WITH_INFO) {
        m_lastError = ociError(p->err);
        OCILobFreeTemporary(p->svc, p->err, lob);
        OCIDescriptorFree(lob, OCI_DTYPE_LOB);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return false;
    }

    OCIBind *bnd = nullptr;
    sword br = OCIBindByName(stmt, &bnd, p->err,
                  reinterpret_cast<const OraText *>(":img"), (sb4)4,
                  &lob, (sb4)sizeof(lob), SQLT_BLOB,
                  nullptr, nullptr, nullptr, 0, nullptr, OCI_DEFAULT);
    if (br != OCI_SUCCESS && br != OCI_SUCCESS_WITH_INFO) {
        m_lastError = ociError(p->err);
        OCILobFreeTemporary(p->svc, p->err, lob);
        OCIDescriptorFree(lob, OCI_DTYPE_LOB);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return false;
    }

    ub4 mode = m_autoCommit ? OCI_COMMIT_ON_SUCCESS : OCI_DEFAULT;
    sword rc = OCIStmtExecute(p->svc, stmt, p->err, 1, 0, nullptr, nullptr, mode);
    if (rc != OCI_SUCCESS && rc != OCI_SUCCESS_WITH_INFO) {
        m_lastError = ociError(p->err);
        OCILobFreeTemporary(p->svc, p->err, lob);
        OCIDescriptorFree(lob, OCI_DTYPE_LOB);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return false;
    }
    ub4 affected = 0;
    OCIAttrGet(stmt, OCI_HTYPE_STMT, &affected, nullptr, OCI_ATTR_ROW_COUNT, p->err);
    m_lastAffected = (int)affected;

    OCILobFreeTemporary(p->svc, p->err, lob);
    OCIDescriptorFree(lob, OCI_DTYPE_LOB);
    OCIHandleFree(stmt, OCI_HTYPE_STMT);
    m_lastError.clear();
    return true;
}

// Run an INSERT/UPDATE that binds text via the :txt placeholder (to a CLOB).
// Writes the text into a temporary CLOB locator (OCILobWrite) and binds that,
// so text of any length stores reliably (old SQLT_LNG bind was size-limited).
bool Db::execWithClob(const std::string &sql, const std::string &text)
{
    Impl *p = m_impl;
    if (!m_connected || !p) { m_lastError = "Not connected."; return false; }

    OCIStmt *stmt = nullptr;
    OCIHandleAlloc(p->env, reinterpret_cast<void **>(&stmt), OCI_HTYPE_STMT, 0, nullptr);
    if (OCIStmtPrepare(stmt, p->err,
                       reinterpret_cast<const OraText *>(sql.c_str()), (ub4)sql.size(),
                       OCI_NTV_SYNTAX, OCI_DEFAULT) != OCI_SUCCESS) {
        m_lastError = ociError(p->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return false;
    }

    OCILobLocator *lob = nullptr;
    OCIDescriptorAlloc(p->env, reinterpret_cast<void **>(&lob), OCI_DTYPE_LOB, 0, nullptr);
    if (OCILobCreateTemporary(p->svc, p->err, lob, 0, SQLCS_IMPLICIT,
                              OCI_TEMP_CLOB, FALSE, OCI_DURATION_SESSION) != OCI_SUCCESS) {
        m_lastError = ociError(p->err);
        if (lob) OCIDescriptorFree(lob, OCI_DTYPE_LOB);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return false;
    }
    if (!text.empty()) {                       // empty -> bind an empty CLOB
        ub4 amt = (ub4)text.size();
        sword wr = OCILobWrite(p->svc, p->err, lob, &amt, 1,
                               const_cast<char *>(text.data()), (ub4)text.size(),
                               OCI_ONE_PIECE, nullptr, nullptr, 0, SQLCS_IMPLICIT);
        if (wr != OCI_SUCCESS && wr != OCI_SUCCESS_WITH_INFO) {
            m_lastError = ociError(p->err);
            OCILobFreeTemporary(p->svc, p->err, lob);
            OCIDescriptorFree(lob, OCI_DTYPE_LOB);
            OCIHandleFree(stmt, OCI_HTYPE_STMT);
            return false;
        }
    }

    OCIBind *bnd = nullptr;
    sword br = OCIBindByName(stmt, &bnd, p->err,
                  reinterpret_cast<const OraText *>(":txt"), (sb4)4,
                  &lob, (sb4)sizeof(lob), SQLT_CLOB,
                  nullptr, nullptr, nullptr, 0, nullptr, OCI_DEFAULT);
    if (br != OCI_SUCCESS && br != OCI_SUCCESS_WITH_INFO) {
        m_lastError = ociError(p->err);
        OCILobFreeTemporary(p->svc, p->err, lob);
        OCIDescriptorFree(lob, OCI_DTYPE_LOB);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return false;
    }

    ub4 mode = m_autoCommit ? OCI_COMMIT_ON_SUCCESS : OCI_DEFAULT;
    sword rc = OCIStmtExecute(p->svc, stmt, p->err, 1, 0, nullptr, nullptr, mode);
    if (rc != OCI_SUCCESS && rc != OCI_SUCCESS_WITH_INFO) {
        m_lastError = ociError(p->err);
        OCILobFreeTemporary(p->svc, p->err, lob);
        OCIDescriptorFree(lob, OCI_DTYPE_LOB);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return false;
    }
    ub4 affected = 0;
    OCIAttrGet(stmt, OCI_HTYPE_STMT, &affected, nullptr, OCI_ATTR_ROW_COUNT, p->err);
    m_lastAffected = (int)affected;

    OCILobFreeTemporary(p->svc, p->err, lob);
    OCIDescriptorFree(lob, OCI_DTYPE_LOB);
    OCIHandleFree(stmt, OCI_HTYPE_STMT);
    m_lastError.clear();
    return true;
}

bool Db::commit()
{
    Impl *p = m_impl;
    if (!m_connected || !p) return false;
    return OCITransCommit(p->svc, p->err, OCI_DEFAULT) == OCI_SUCCESS;
}

bool Db::rollback()
{
    Impl *p = m_impl;
    if (!m_connected || !p) return false;
    return OCITransRollback(p->svc, p->err, OCI_DEFAULT) == OCI_SUCCESS;
}
