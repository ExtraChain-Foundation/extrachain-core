/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 */

#include "utils/db_schema.h"

const std::vector<std::string_view>& SqlValidator::get_reserved_words() {
    static const std::vector<std::string_view> reserved_words = {
        "ADD",      "ALL",    "ALTER",  "AND",        "ANY",     "AS",       "ASC",      "BETWEEN", "BY",
        "CASE",     "CHECK",  "COLUMN", "CONSTRAINT", "CREATE",  "DATABASE", "DEFAULT",  "DELETE",  "DESC",
        "DISTINCT", "DROP",   "EXEC",   "EXISTS",     "FOREIGN", "FROM",     "FULL",     "GROUP",   "HAVING",
        "IN",       "INDEX",  "INNER",  "INSERT",     "INTO",    "IS",       "JOIN",     "KEY",     "LEFT",
        "LIKE",     "LIMIT",  "NOT",    "NULL",       "OR",      "ORDER",    "OUTER",    "PRIMARY", "PROCEDURE",
        "RIGHT",    "ROWNUM", "SELECT", "SET",        "TABLE",   "TOP",      "TRUNCATE", "UNION",   "UNIQUE",
        "UPDATE",   "VALUES", "VIEW",   "WHERE"
    };
    return reserved_words;
}

namespace {
    constexpr std::size_t MaximumIdentifier = 128;
}

std::expected<void, SqlCreateError> SqlValidator::validate_identifier(std::string_view identifier) {
    if (identifier.empty()) {
        return std::unexpected(SqlCreateError::EmptyIdentifier);
    }

    // std::regex recurses on each character, and a long name from the network overflowed the stack
    const auto word = [](char character, bool first) {
        return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || character == '_'
               || (!first && character >= '0' && character <= '9');
    };
    bool valid = identifier.size() <= MaximumIdentifier && word(identifier.front(), true);
    for (const char character : identifier.substr(1)) {
        valid = valid && word(character, false);
    }
    if (!valid) {
        return std::unexpected(SqlCreateError::InvalidIdentifierFormat);
    }

    auto upper_identifier = std::string(identifier);
    std::transform(upper_identifier.begin(), upper_identifier.end(), upper_identifier.begin(), ::toupper);

    for (auto& word : get_reserved_words()) {
        if (upper_identifier == word) {
            return std::unexpected(SqlCreateError::ReservedKeyword);
        }
    }

    return {};
}

std::expected<void, SqlCreateError> SqlValidator::validate_value(std::string_view value) {
    if (value.find_first_of("'\";") != std::string_view::npos) {
        return std::unexpected(SqlCreateError::SqlInjectionRisk);
    }
    return {};
}

std::string SqlValidator::escape_string(std::string_view value) {
    std::string result;
    result.reserve(value.size() + 2);
    result.push_back('\'');

    for (char c : value) {
        if (c == '\'') {
            result.append("''");
        } else {
            result.push_back(c);
        }
    }

    result.push_back('\'');
    return result;
}

// DbColumn implementation
DbColumn::DbColumn()
    : m_type(ColumnType::Integer) {
}

DbColumn::DbColumn(std::string_view name, ColumnType type)
    : m_type(type) {
    if (auto validation = SqlValidator::validate_identifier(name); !validation) {
        m_validation_error = validation.error();
    }
    m_name = std::string(name);
}

DbColumn& DbColumn::primary_key(SqlAutoincrement autoincrement) {
    m_is_primary_key = true;
    if (autoincrement == SqlAutoincrement::Yes) {
        if (m_type != ColumnType::Integer) {
            m_validation_error = SqlCreateError::AutoincrementNotInteger;
        } else {
            m_is_autoincrement = true;
        }
    }
    return *this;
}

DbColumn& DbColumn::not_null() {
    m_is_not_null = true;
    return *this;
}

DbColumn& DbColumn::unique() {
    m_is_unique = true;
    return *this;
}

DbColumn& DbColumn::default_value(std::string_view value) {
    if (auto validation = SqlValidator::validate_value(value); !validation) {
        m_validation_error = validation.error();
    } else {
        m_default_value = fmt::format("DEFAULT {}", value);
    }
    return *this;
}

DbColumn& DbColumn::default_literal(std::string_view value) {
    if (value.find('\0') != std::string_view::npos) {
        m_validation_error = SqlCreateError::SqlInjectionRisk;
    } else {
        m_default_value = "DEFAULT " + SqlValidator::escape_string(value);
    }
    return *this;
}

DbColumn& DbColumn::check(std::string_view condition) {
    if (auto validation = SqlValidator::validate_value(condition); !validation) {
        m_validation_error = validation.error();
    } else {
        m_checks.push_back(fmt::format("CHECK ({})", condition));
    }
    return *this;
}

std::string_view DbColumn::get_type_name() const {
    switch (m_type) {
    case ColumnType::Integer:
        return "INTEGER";
    case ColumnType::Real:
        return "REAL";
    case ColumnType::Text:
        return "TEXT";
    case ColumnType::Blob:
        return "BLOB";
    case ColumnType::Json:
        return "JSON";
    }
    return ""; // Should never happen
}

std::expected<std::string, SqlCreateError> DbColumn::to_sql() const {
    if (m_validation_error) {
        return std::unexpected(*m_validation_error);
    }

    std::string sql = fmt::format("{} {}", m_name, get_type_name());

    if (m_is_primary_key) {
        sql += " PRIMARY KEY";
        if (m_is_autoincrement) {
            sql += " AUTOINCREMENT";
        }
    }
    if (m_is_not_null)
        sql += " NOT NULL";
    if (m_is_unique)
        sql += " UNIQUE";
    if (!m_default_value.empty())
        sql += " " + m_default_value;
    for (const auto& check : m_checks) {
        sql += " " + check;
    }

    return sql;
}

const std::optional<SqlCreateError>& DbColumn::validation_error() const {
    return m_validation_error;
}

// DbSchema implementation
DbSchema::DbSchema(std::string_view table_name) {
    if (auto validation = SqlValidator::validate_identifier(table_name); !validation) {
        m_validation_error = validation.error();
    }
    m_table_name = std::string(table_name);
}

DbSchema::DbSchema(const DbSchema& other)
    : m_table_name(other.m_table_name)
    , m_validation_error(other.m_validation_error)
    , m_table_constraints(other.m_table_constraints) {
    m_columns.reserve(other.m_columns.size());

    for (const auto& column : other.m_columns) {
        if (column) {
            m_columns.push_back(std::make_unique<DbColumn>(*column));
        }
    }
}

DbSchema& DbSchema::add_column(const DbColumn& column) {
    if (column.validation_error()) {
        m_validation_error = column.validation_error();
    }
    m_columns.push_back(std::make_unique<DbColumn>(column));
    return *this;
}

DbSchema& DbSchema::add_column(DbColumn&& column) {
    if (column.validation_error()) {
        m_validation_error = column.validation_error();
    }
    m_columns.push_back(std::make_unique<DbColumn>(std::move(column)));
    return *this;
}

std::string DbSchema::table_name() {
    return m_table_name;
}

void DbSchema::set_table_name(std::string table_name) {
    this->m_table_name = table_name;
}

std::expected<std::string, SqlCreateError> DbSchema::to_sql() const {
    if (m_validation_error) {
        return std::unexpected(*m_validation_error);
    }

    std::string sql = fmt::format("CREATE TABLE IF NOT EXISTS {} (\n", m_table_name);

    for (size_t i = 0; i < m_columns.size(); ++i) {
        auto column_sql = m_columns[i]->to_sql();
        if (!column_sql) {
            return std::unexpected(column_sql.error());
        }

        sql += "    " + *column_sql;
        if (i < m_columns.size() - 1 || !m_table_constraints.empty()) {
            sql += ",";
        }
        sql += "\n";
    }

    for (size_t i = 0; i < m_table_constraints.size(); ++i) {
        sql += "    " + m_table_constraints[i];
        if (i < m_table_constraints.size() - 1) {
            sql += ",";
        }
        sql += "\n";
    }

    sql += ");";
    return sql;
}

const std::optional<SqlCreateError>& DbSchema::validation_error() const {
    return m_validation_error;
}

DbSchema& DbSchema::operator=(const DbSchema& other) {
    if (this != &other) {
        m_table_name        = other.m_table_name;
        m_validation_error  = other.m_validation_error;
        m_table_constraints = other.m_table_constraints;

        m_columns.clear();
        m_columns.reserve(other.m_columns.size());

        for (const auto& column : other.m_columns) {
            if (column) {
                m_columns.push_back(std::make_unique<DbColumn>(*column));
            }
        }
    }
    return *this;
}

// SQLite literals implementation
namespace sqlite::literals {

    DbColumn operator""_int(const char* name, size_t) {
        return DbColumn(name, ColumnType::Integer);
    }

    DbColumn operator""_real(const char* name, size_t) {
        return DbColumn(name, ColumnType::Real);
    }

    DbColumn operator""_text(const char* name, size_t) {
        return DbColumn(name, ColumnType::Text);
    }

    DbColumn operator""_blob(const char* name, size_t) {
        return DbColumn(name, ColumnType::Blob);
    }

    DbColumn operator""_json(const char* name, size_t) {
        return DbColumn(name, ColumnType::Json);
    }

} // namespace sqlite::literals
