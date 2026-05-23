# SPDX-License-Identifier: MIT
#
# Controller SQLite layer:
#   * Connection / Statement RAII wrappers over sqlite3 C API
#   * Forward-only Migrator that runs migrations/*.sql files
#   * One repository per table (users, sessions, audit_log,
#     login_attempts, instances)
#
# OBJECT library, matching src/log and src/instance — composed into
# controller_core in the root CMakeLists.txt. SQLite3 is provided via the
# root's find_package(SQLite3 REQUIRED).

add_library(controller_db OBJECT
    connection.hpp connection.cpp
    migrations.hpp migrations.cpp
    pool.hpp pool.cpp
    repositories/users_repo.hpp           repositories/users_repo.cpp
    repositories/sessions_repo.hpp        repositories/sessions_repo.cpp
    repositories/audit_repo.hpp           repositories/audit_repo.cpp
    repositories/login_attempts_repo.hpp  repositories/login_attempts_repo.cpp
    repositories/instances_repo.hpp       repositories/instances_repo.cpp
)

# Public include = src/, so callers address headers as "db/connection.hpp"
# matching the existing "log/parser.hpp" / "instance/config.hpp" style.
target_include_directories(controller_db PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

target_link_libraries(controller_db
    PUBLIC
        Drogon::Drogon          # for jsoncpp + trantor logger
        SQLite3::SQLite3        # primary dep — the wrappers + repos call sqlite3_*
    PRIVATE
        controller_warnings
)
