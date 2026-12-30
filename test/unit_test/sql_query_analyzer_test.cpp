// Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <map>

#include "../../driver/util/sql_query_analyzer.h"

#include "../../driver/dialect/dialect_aurora_mysql.h"
#include "../../driver/dialect/dialect_aurora_postgres.h"

class SqlQueryAnalyzerTest : public testing::Test {
protected:
    DBC* dbc_manual_commit_;
    DBC* dbc_auto_commit_;
    // Runs once per suite
    static void SetUpTestSuite() {}
    static void TearDownTestSuite() {}

    void SetUp() override {
        dbc_manual_commit_ = new DBC();
        dbc_manual_commit_->auto_commit = false;
        dbc_auto_commit_ = new DBC();
        dbc_auto_commit_->auto_commit = true;
    }
    void TearDown() override {
        if (dbc_manual_commit_) delete dbc_manual_commit_;
        if (dbc_auto_commit_) delete dbc_auto_commit_;
    }
};

TEST_F(SqlQueryAnalyzerTest, GetFirstSqlStatement) {
    EXPECT_STREQ("SELECT 1", SqlQueryAnalyzer::GetFirstSqlStatement("select 1; GARBAGE VALUE;").c_str());
    EXPECT_STREQ("SELECT 1", SqlQueryAnalyzer::GetFirstSqlStatement("SELECT 1; GARBAGE VALUE;").c_str());
    EXPECT_STREQ("SELECT 1", SqlQueryAnalyzer::GetFirstSqlStatement("     SELECT 1; GARBAGE VALUE;").c_str());
    EXPECT_STREQ("SELECT 1", SqlQueryAnalyzer::GetFirstSqlStatement("/* Comment */ SELECT /* Comment */ 1 /* Comment */; GARBAGE VALUE;").c_str());
    EXPECT_STREQ("SET AUTOCOMMIT = 1", SqlQueryAnalyzer::GetFirstSqlStatement("set autocommit = 1").c_str());
    EXPECT_STREQ("SET AUTOCOMMIT=1", SqlQueryAnalyzer::GetFirstSqlStatement("set autocommit=1").c_str());
    EXPECT_STREQ("SET AUTOCOMMIT=1", SqlQueryAnalyzer::GetFirstSqlStatement("set   /* Comment */   autocommit=1").c_str());
}

TEST_F(SqlQueryAnalyzerTest, DoesOpenTransaction) {
    // True
    EXPECT_TRUE(SqlQueryAnalyzer::DoesOpenTransaction("begin"));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesOpenTransaction("/**/ begin"));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesOpenTransaction("begin /**/ "));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesOpenTransaction("begin /* Comment */ transaction"));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesOpenTransaction("start TRANSACTION"));
    // False
    EXPECT_FALSE(SqlQueryAnalyzer::DoesOpenTransaction("Rollback"));
    EXPECT_FALSE(SqlQueryAnalyzer::DoesOpenTransaction("SELECT 1234;"));
}

TEST_F(SqlQueryAnalyzerTest, DoesCloseTransaction) {
    // True
    EXPECT_TRUE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_auto_commit_, "rollback"));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_auto_commit_, "commit"));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_auto_commit_, "end"));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_auto_commit_, "abort"));
    // False
    EXPECT_FALSE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_auto_commit_, "select 1"));
    EXPECT_FALSE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_auto_commit_, "SELECT 1234"));

    // True | w/o Autocommit
    EXPECT_TRUE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "set autocommit = 1"));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "     set autocommit = 1     "));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "  set autocommit=1  "));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "set autocommit = true"));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "set autocommit = on"));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "set autocommit to on"));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "set autocommit TO on"));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "set autocommit tO true"));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "set autocommit To on"));
    // False | w/o Autocommit
    EXPECT_FALSE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "set autocommit = false"));
    EXPECT_FALSE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "set autocommit = 0"));
    EXPECT_FALSE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "set autocommit = off"));
    EXPECT_FALSE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "set autocommit = garbage"));
    EXPECT_FALSE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "set autocommit to false"));
    EXPECT_FALSE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "set autocommit TO 0"));
    EXPECT_FALSE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "set autocommit tO off"));
    EXPECT_FALSE(SqlQueryAnalyzer::DoesCloseTransaction(dbc_manual_commit_, "set autocommit To garbage"));
}

TEST_F(SqlQueryAnalyzerTest, IsStatementSettingAutoCommit) {
    // True
    EXPECT_TRUE(SqlQueryAnalyzer::IsStatementSettingAutoCommit("SET AUTOCOMMIT"));
    EXPECT_TRUE(SqlQueryAnalyzer::IsStatementSettingAutoCommit("              SET AUTOCOMMIT"));
    EXPECT_TRUE(SqlQueryAnalyzer::IsStatementSettingAutoCommit("/* Comment */ Set autocommit"));
    EXPECT_TRUE(SqlQueryAnalyzer::IsStatementSettingAutoCommit("/* Comment */ Set autocommit    "));
    EXPECT_TRUE(SqlQueryAnalyzer::IsStatementSettingAutoCommit("Set /* Comment */ autocommit"));
    // False
    EXPECT_FALSE(SqlQueryAnalyzer::IsStatementSettingAutoCommit("select 1"));
    EXPECT_FALSE(SqlQueryAnalyzer::IsStatementSettingAutoCommit("SELECT 1234"));
}

// Only a statement that starts with SET AUTOCOMMIT, after any comments, sets autocommit: not the words elsewhere in it.
TEST_F(SqlQueryAnalyzerTest, IsStatementSettingAutoCommit_OnlyASetAutoCommitStatement) {
    EXPECT_TRUE(SqlQueryAnalyzer::IsStatementSettingAutoCommit("-- note\nset autocommit = 0"));
    EXPECT_TRUE(SqlQueryAnalyzer::IsStatementSettingAutoCommit("/* a\nnote */ set autocommit = 0"));
    EXPECT_FALSE(SqlQueryAnalyzer::IsStatementSettingAutoCommit("SELECT 1 -- set autocommit"));
    EXPECT_FALSE(SqlQueryAnalyzer::IsStatementSettingAutoCommit("SET autocommit_mode = 1"));
    EXPECT_FALSE(SqlQueryAnalyzer::IsStatementSettingAutoCommit("UPDATE t SET autocommit_mode = 'x'"));
    EXPECT_FALSE(SqlQueryAnalyzer::IsStatementSettingAutoCommit("UPDATE t SET a = 1 WHERE note = 'reset autocommit'"));
}

// The value is one word, quoted or not: 1, ON or TRUE is on, 0, OFF or FALSE off; any other value, such as CONTENT,
// DEFAULT or a variable, is unknown.
TEST_F(SqlQueryAnalyzerTest, GetAutoCommitValueFromSqlStatement_ReadsOneWord) {
    const std::optional<bool> unknown;
    EXPECT_EQ(unknown, SqlQueryAnalyzer::GetAutoCommitValueFromSqlStatement("set autocommit = content"));
    EXPECT_EQ(unknown, SqlQueryAnalyzer::GetAutoCommitValueFromSqlStatement("set autocommit = default"));
    EXPECT_EQ(unknown, SqlQueryAnalyzer::GetAutoCommitValueFromSqlStatement("set autocommit = @saved"));
    EXPECT_EQ(std::optional<bool>(false), SqlQueryAnalyzer::GetAutoCommitValueFromSqlStatement("set autocommit = 'off'"));
    EXPECT_EQ(std::optional<bool>(true), SqlQueryAnalyzer::GetAutoCommitValueFromSqlStatement("set autocommit = 'on'"));
    EXPECT_EQ(std::optional<bool>(true), SqlQueryAnalyzer::GetAutoCommitValueFromSqlStatement("set autocommit = 1, sql_mode = ''"));
    EXPECT_EQ(std::optional<bool>(true), SqlQueryAnalyzer::GetAutoCommitValueFromSqlStatement("set autocommit := 1"));
}

TEST_F(SqlQueryAnalyzerTest, DoesSetReadOnlyMysql) {
    std::shared_ptr<Dialect> dialect = std::make_shared<DialectAuroraMySql>();
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" select 1 ", dialect), std::nullopt);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" select /* COMMENT */ 1 ", dialect), std::nullopt);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" SET session transaction read only ", dialect), true);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session transaction read /* COMMENT */ only ", dialect), true);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" /* COMMENT */ set session transaction read /* COMMENT */ only ", dialect), true);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session transaction read write ", dialect), false);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" /* COMMENT */ set session transaction /* COMMENT */ read write ", dialect), false);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session transaction /* COMMENT */ read write ", dialect), false);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session transaction read only;,  select 1", dialect), true);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session  /* COMMENT */transaction read only/* COMMENT */; select 1", dialect), true);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" select 1; set session transaction read only; ", dialect), true);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session transaction READ ONLY; set session transaction read write; ", dialect), false);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session transaction read write; set session transaction read only; ", dialect), true);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session transaction read write; select 1", dialect), false);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" select 1; set session transaction read write; select 1", dialect), false);
}

TEST_F(SqlQueryAnalyzerTest, DoesSetReadOnlyPg) {
    std::shared_ptr<Dialect> dialect = std::make_shared<DialectAuroraPostgres>();
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" select 1 ", dialect), std::nullopt);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" select /* COMMENT */ 1 ", dialect), std::nullopt);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" SET session characteristics as transaction read only ", dialect), true);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session characteristics as transaction read /* COMMENT */ only ", dialect), true);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" /* COMMENT */ set session characteristics as transaction read /* COMMENT */ only ", dialect), true);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session characteristics as transaction read write ", dialect), false);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" /* COMMENT */ set session characteristics as transaction /* COMMENT */ read write ", dialect), false);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session characteristics as transaction /* COMMENT */ read write ", dialect), false);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session characteristics as transaction read only;,  select 1", dialect), true);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session  /* COMMENT */characteristics as transaction read only/* COMMENT */; select 1", dialect), true);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" select 1; set session characteristics as transaction read only; ", dialect), true);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session characteristics as transaction READ ONLY; set session characteristics as transaction read write; ", dialect), false);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session characteristics as transaction read write; set session characteristics as transaction read only; ", dialect), true);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" set session characteristics as transaction read write; select 1", dialect), false);
    EXPECT_EQ(SqlQueryAnalyzer::DoesSetReadOnly(" select 1; set session characteristics as transaction read write; select 1", dialect), false);
}

// A long text after a /* that doesn't close, or a long run of spaces, is read without running out of stack.
TEST_F(SqlQueryAnalyzerTest, LongTextIsAnalyzed) {
    const std::string long_text(1000000, 'x');
    const std::string spaces(1000000, ' ');
    EXPECT_FALSE(SqlQueryAnalyzer::DoesOpenTransaction("INSERT INTO t VALUES ('/*', '" + long_text + "')"));
    EXPECT_TRUE(SqlQueryAnalyzer::DoesOpenTransaction("BEGIN" + spaces + "/* " + long_text + " */"));
    EXPECT_EQ("SELECT 1", SqlQueryAnalyzer::GetFirstSqlStatement("SELECT" + spaces + "1"));
}

TEST_F(SqlQueryAnalyzerTest, IsReadOnlyStatement) {
    EXPECT_TRUE(SqlQueryAnalyzer::IsReadOnlyStatement("SELECT 1"));
    EXPECT_TRUE(SqlQueryAnalyzer::IsReadOnlyStatement("  /* c */ select count(*) from t;"));
    EXPECT_TRUE(SqlQueryAnalyzer::IsReadOnlyStatement("SHOW TABLES"));
    EXPECT_TRUE(SqlQueryAnalyzer::IsReadOnlyStatement("SELECT 1; SELECT 2"));

    EXPECT_FALSE(SqlQueryAnalyzer::IsReadOnlyStatement(""));
    EXPECT_FALSE(SqlQueryAnalyzer::IsReadOnlyStatement("INSERT INTO t VALUES (1)"));
    EXPECT_FALSE(SqlQueryAnalyzer::IsReadOnlyStatement("UPDATE t SET a = 1"));
    EXPECT_FALSE(SqlQueryAnalyzer::IsReadOnlyStatement("SELECT 1; INSERT INTO t VALUES (1)"));
    EXPECT_FALSE(SqlQueryAnalyzer::IsReadOnlyStatement("SELECT * FROM t FOR UPDATE"));
    EXPECT_FALSE(SqlQueryAnalyzer::IsReadOnlyStatement("SELECT * FROM t FOR SHARE"));
    EXPECT_FALSE(SqlQueryAnalyzer::IsReadOnlyStatement("SELECT a INTO u FROM t"));
}
