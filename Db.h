#pragma once
//
// Database layer interface. The UI talks ONLY to this class and never to OCI
// directly. There are two implementations:
//   DbStub.cpp  - fake data, no dependencies  (build this first to test the UI)
//   DbOci.cpp   - real Oracle via OCI          (build this when ready)
// Both compile against this same header, so swapping is a one-file change.
//
#include <string>
#include <vector>
#include <map>

struct ConnectionInfo {
    std::string host    = "localhost";
    int         port    = 1521;
    std::string service = "ORCLPDB1";
    std::string user;
    std::string password;

    // ---- Cloud wallet support (Autonomous Database) ----
    // If walletDir is set, OCI uses the wallet and connects by tnsName
    // instead of host/port/service.
    std::string walletDir;   // folder containing tnsnames.ora, cwallet.sso, ...
    std::string tnsName;     // e.g. "dpsqltest_high"

    bool usesWallet() const { return !walletDir.empty() && !tnsName.empty(); }
    // True when we should connect by the TNS alias (cloud wallet, a plain
    // tnsnames.ora folder, or a system/default TNS_ADMIN) instead of EZCONNECT.
    bool usesTns() const { return !tnsName.empty(); }

    // EZCONNECT form understood by OCI: "host:port/service"
    std::string connectString() const;
};

struct QueryResult {
    bool ok        = false;
    bool isSelect  = false;
    std::string message;
    std::vector<std::string>              columns;
    std::vector<std::vector<std::string>> rows;
    int  rowsAffected = 0;
    bool truncated  = false;   // true if a row limit cut the result short (more rows exist)
    // Per-column kind: 0 = normal text, 1 = CLOB/text, 2 = BLOB/binary.
    std::vector<int> colKind;
    // Each row's Oracle ROWID (for exact-row updates); empty if not available.
    std::vector<std::string> rowids;
    // Raw bytes for BLOB cells, keyed by (rowIndex*100000 + colIndex).
    // The cell's text shows "[BLOB n bytes]"; the bytes live here for viewing.
    std::map<long long, std::vector<unsigned char>> blobCells;
};

struct Impl;   // opaque; defined only inside DbOci.cpp (PIMPL idiom)

class Db {
public:
    Db();
    ~Db();

    bool connect(const ConnectionInfo &info);
    void disconnect();
    bool isConnected() const { return m_connected; }

    QueryResult execute(const std::string &sql, int maxRows = 0);
    std::vector<std::string> listObjects(const std::string &type); // "TABLE", ...
    std::string getDdl(const std::string &metaType, const std::string &name);
    std::string fetchDbmsOutput();   // drains DBMS_OUTPUT buffer (one call)
    // Run an INSERT/UPDATE whose single :img bind is the given binary (BLOB).
    bool execWithBlob(const std::string &sql, const std::vector<unsigned char> &bytes);
    // Run an INSERT/UPDATE whose single :txt bind is the given text (CLOB).
    bool execWithClob(const std::string &sql, const std::string &text);

    bool commit();
    bool rollback();
    void setAutoCommit(bool on) { m_autoCommit = on; }
    bool autoCommit() const { return m_autoCommit; }
    int  lastAffected() const { return m_lastAffected; }

    const std::string &lastError() const { return m_lastError; }

private:
    bool        m_connected = false;
    bool        m_autoCommit = true;    // commit DML automatically by default
    int         m_lastAffected = 0;     // rows affected by last execWithBlob
    std::string m_lastError;
    Impl       *m_impl = nullptr;   // OCI handles live here (unused by the stub)
};
