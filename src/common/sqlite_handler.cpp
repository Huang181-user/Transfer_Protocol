#include "common/sqlite_handler.h"
#include "common/logger.h"

SQLiteHandler::SQLiteHandler() : db(nullptr) {}

SQLiteHandler::~SQLiteHandler() {
    if (db) sqlite3_close(db);
}

bool SQLiteHandler::initialize_database(const std::string& db_path) {
    db_file_path = db_path;

    int rc = sqlite3_open_v2(
        db_path.c_str(),
        &db,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
        nullptr
    );

    if (rc != SQLITE_OK) {
        ZHI_LOG_ERR("[SQLITE-INIT] Cannot open database: " +
                    std::string(sqlite3_errmsg(db)));
        return false;
    }

    char* err_msg = nullptr;
    sqlite3_exec(
        db,
        "PRAGMA journal_mode=WAL; PRAGMA foreign_keys=ON;",
        nullptr,
        nullptr,
        &err_msg
    );
    if (err_msg) sqlite3_free(err_msg);

    const char* init_sql =
        "CREATE TABLE IF NOT EXISTS users ("
        "id INTEGER PRIMARY KEY, username TEXT UNIQUE, password_hash TEXT, "
        "system_uid INTEGER, shared_path TEXT, permission TEXT);"
        "CREATE TABLE IF NOT EXISTS active_sessions ("
        "id INTEGER PRIMARY KEY, user_id INTEGER, token_hash TEXT UNIQUE, "
        "local_ip TEXT, tailscale_ip TEXT, hardware_hash TEXT, "
        "last_seen DATETIME DEFAULT CURRENT_TIMESTAMP);";

    err_msg = nullptr;
    rc = sqlite3_exec(db, init_sql, nullptr, nullptr, &err_msg);
    if (rc != SQLITE_OK) {
        ZHI_LOG_ERR("[SQLITE-TABLE] " +
                    std::string(err_msg ? err_msg : "Unknown error"));
        if (err_msg) sqlite3_free(err_msg);
        return false;
    }

    ZHI_LOG_INFO("[SQLITE-INIT] Database ready: " + db_path);
    return true;
}

bool SQLiteHandler::authenticate_user(
    const std::string& username,
    const std::string& pre_hashed_password,
    UserRecord& out_user
) {
    const char* sql =
        "SELECT id, username, password_hash, system_uid, shared_path, permission "
        "FROM users WHERE username = ?;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;

    sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);

    bool success = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto* hash = sqlite3_column_text(stmt, 2);
        if (hash && pre_hashed_password == reinterpret_cast<const char*>(hash)) {
            out_user.id = sqlite3_column_int(stmt, 0);
            out_user.username = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
            out_user.password_hash = reinterpret_cast<const char*>(hash);
            out_user.system_uid = sqlite3_column_int(stmt, 3);

            const auto* shared_path = sqlite3_column_text(stmt, 4);
            out_user.shared_path = shared_path
                ? reinterpret_cast<const char*>(shared_path) : "";

            const auto* permission = sqlite3_column_text(stmt, 5);
            out_user.permission = permission
                ? reinterpret_cast<const char*>(permission) : "";

            success = true;
        }
    }

    sqlite3_finalize(stmt);
    return success;
}

bool SQLiteHandler::add_active_session(
    int user_id,
    const std::string& token_hash,
    const std::string& local_ip,
    const std::string& tailscale_ip,
    const std::string& hardware_hash
) {
    const char* sql =
        "INSERT OR REPLACE INTO active_sessions "
        "(user_id, token_hash, local_ip, tailscale_ip, hardware_hash, last_seen) "
        "VALUES (?, ?, ?, ?, ?, CURRENT_TIMESTAMP);";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;

    sqlite3_bind_int(stmt, 1, user_id);
    sqlite3_bind_text(stmt, 2, token_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, local_ip.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, tailscale_ip.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, hardware_hash.c_str(), -1, SQLITE_TRANSIENT);

    bool success = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return success;
}

bool SQLiteHandler::verify_session_token(
    const std::string& token_hash,
    const std::string& hardware_hash,
    UserRecord& out_user
) {
    const char* sql =
        "SELECT u.id, u.username, u.system_uid, u.shared_path, "
        "s.hardware_hash FROM active_sessions s "
        "JOIN users u ON s.user_id = u.id WHERE s.token_hash = ?;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;

    sqlite3_bind_text(stmt, 1, token_hash.c_str(), -1, SQLITE_TRANSIENT);

    bool success = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto* stored_hwid = sqlite3_column_text(stmt, 4);
        if (stored_hwid &&
            hardware_hash == reinterpret_cast<const char*>(stored_hwid)) {
            out_user.id = sqlite3_column_int(stmt, 0);
            out_user.username = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
            out_user.system_uid = sqlite3_column_int(stmt, 2);

            const auto* shared_path = sqlite3_column_text(stmt, 3);
            out_user.shared_path = shared_path
                ? reinterpret_cast<const char*>(shared_path) : "";

            success = true;
        }
    }

    sqlite3_finalize(stmt);

    if (success) {
        sqlite3_stmt* update = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "UPDATE active_sessions SET last_seen=CURRENT_TIMESTAMP "
                "WHERE token_hash=?;",
                -1,
                &update,
                nullptr
            ) == SQLITE_OK) {
            sqlite3_bind_text(update, 1, token_hash.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(update);
            sqlite3_finalize(update);
        }
    }

    return success;
}

bool SQLiteHandler::update_session_roaming(
    const std::string& token_hash,
    const std::string& new_ip,
    bool is_local_ip
) {
    const char* sql = is_local_ip
        ? "UPDATE active_sessions SET local_ip=?, last_seen=CURRENT_TIMESTAMP "
          "WHERE token_hash=?;"
        : "UPDATE active_sessions SET tailscale_ip=?, last_seen=CURRENT_TIMESTAMP "
          "WHERE token_hash=?;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;

    sqlite3_bind_text(stmt, 1, new_ip.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, token_hash.c_str(), -1, SQLITE_TRANSIENT);

    bool success = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return success;
}

bool SQLiteHandler::terminate_session(const std::string& token_hash) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            db,
            "DELETE FROM active_sessions WHERE token_hash=?;",
            -1,
            &stmt,
            nullptr
        ) != SQLITE_OK)
        return false;

    sqlite3_bind_text(stmt, 1, token_hash.c_str(), -1, SQLITE_TRANSIENT);
    bool success = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return success;
}
