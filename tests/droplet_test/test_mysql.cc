#include <droplet/db.h>
#include <droplet/scheduler/iomanager.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>

#ifdef DROPLET_WITH_MYSQL
namespace droplet::db {
namespace {
MysqlConfig config() {
  auto env = [](const char* key, const char* fallback) {
    auto* value = std::getenv(key);
    return value ? value : fallback;
  };
  MysqlConfig c;
  c.host = env("DROPLET_MYSQL_HOST", "127.0.0.1");
  c.port =
      static_cast<unsigned int>(std::stoul(env("DROPLET_MYSQL_PORT", "3306")));
  c.user = env("DROPLET_MYSQL_USER", "droplet");
  c.password = env("DROPLET_MYSQL_PASS", "ranx");
  c.database = env("DROPLET_MYSQL_DB", "droplet");
  return c;
}
TEST(Mysql, PreparedValuesAndTransactions) {
  if (!std::getenv("DROPLET_MYSQL_HOST")) GTEST_SKIP();
  auto conn = CreateMysqlFactory(config())->create();
  ASSERT_TRUE(conn) << conn.error().message;
  auto& c = **conn;
  auto table = "droplet_test_" +
               std::to_string(
                   std::chrono::steady_clock::now().time_since_epoch().count());
  ASSERT_TRUE(
      c.execute("CREATE TEMPORARY TABLE " + table +
                " (id BIGINT AUTO_INCREMENT PRIMARY KEY, n INT, i BIGINT, u "
                "BIGINT UNSIGNED, d DOUBLE, s BLOB) ENGINE=InnoDB"));
  std::string bytes("a\0b", 3);
  auto insert =
      c.prepare("INSERT INTO " + table + " (n,i,u,d,s) VALUES (?,?,?,?,?)");
  ASSERT_TRUE(insert) << insert.error().message;
  auto& stmt = **insert;
  EXPECT_FALSE(stmt.bindNull(0));
  ASSERT_TRUE(stmt.bindNull(1));
  ASSERT_TRUE(stmt.bindInt64(2, -123));
  ASSERT_TRUE(stmt.bindUint64(3, UINT64_MAX));
  ASSERT_TRUE(stmt.bindDouble(4, 3.25));
  ASSERT_TRUE(stmt.bindString(5, bytes));
  {
    auto tx = c.beginTransaction();
    ASSERT_TRUE(tx);
    ASSERT_TRUE(c.inTransaction());
    auto wrote = stmt.execute();
    ASSERT_TRUE(wrote) << wrote.error().message;
    EXPECT_EQ(wrote->affected_rows, 1u);
    EXPECT_GT(wrote->last_insert_id, 0u);
    ASSERT_TRUE((*tx)->commit());
  }
  {
    auto tx = c.beginTransaction();
    ASSERT_TRUE(tx);
    ASSERT_TRUE(c.execute("DELETE FROM " + table));
  }
  EXPECT_FALSE(c.inTransaction());
  auto read = c.prepare("SELECT n,i,u,d,s FROM " + table + " WHERE i=?");
  ASSERT_TRUE(read);
  ASSERT_TRUE((*read)->bindInt64(1, -123));
  auto rows = (*read)->query();
  ASSERT_TRUE(rows) << rows.error().message;
  auto& r = **rows;
  ASSERT_TRUE(r.next());
  EXPECT_EQ(r.findColumn("s"), 4u);
  EXPECT_TRUE(r.isNull(0));
  EXPECT_EQ(r.getInt64(1).value(), -123);
  EXPECT_EQ(r.getUint64(2).value(), UINT64_MAX);
  EXPECT_DOUBLE_EQ(r.getDouble(3).value(), 3.25);
  EXPECT_EQ(r.getString(4).value(), bytes);
  EXPECT_FALSE(r.next());
  ASSERT_TRUE((*read)->reset());
  ASSERT_TRUE(c.execute("DROP TEMPORARY TABLE " + table));
}
TEST(Mysql, QueriesFromConcurrentFibers) {
  if (!std::getenv("DROPLET_MYSQL_HOST")) GTEST_SKIP();
  ConnectionPool pool(CreateMysqlFactory(config()), {.max_size = 2},
                      std::make_shared<DbExecutor>(4));
  IOManager iom(2, false);
  std::promise<void> done;
  std::atomic<int> remaining{12};
  for (int i = 0; i < 12; ++i) {
    iom.addTask([&, i] {
      auto result = pool.query("SELECT " + std::to_string(i));
      EXPECT_TRUE(result);
      if (result && (*result)->next()) {
        EXPECT_EQ((*result)->getInt64(0).value_or(-1), i);
      } else {
        ADD_FAILURE() << "Missing query row";
      }
      if (--remaining == 0) done.set_value();
    });
  }
  EXPECT_EQ(done.get_future().wait_for(std::chrono::seconds(30)),
            std::future_status::ready);
  iom.stop();
  EXPECT_EQ(pool.stats().in_use, 0u);
}

TEST(Mysql, VariadicParameterizedQueryAndExecute) {
  if (!std::getenv("DROPLET_MYSQL_HOST")) GTEST_SKIP();
  ConnectionPool pool(CreateMysqlFactory(config()), {.max_size = 2},
                      std::make_shared<DbExecutor>(2));
  auto conn = pool.acquire();
  ASSERT_TRUE(conn) << conn.error().message;
  auto& c = **conn;
  const std::string table = "droplet_variadic_test";
  ASSERT_TRUE(c.execute(
      "CREATE TEMPORARY TABLE " + table +
      "(id INT AUTO_INCREMENT PRIMARY KEY, n INT NULL, i BIGINT, d DOUBLE, s VARCHAR(64))"));

  std::optional<int> empty_opt = std::nullopt;
  auto ins = c.execute("INSERT INTO " + table + "(n,i,d,s) VALUES (?,?,?,?)",
                       empty_opt, -7, 2.5, "hello'world");
  ASSERT_TRUE(ins) << ins.error().message;
  EXPECT_EQ(ins->affected_rows, 1u);

  auto rows = c.query("SELECT n,i,d,s FROM " + table + " WHERE i=? AND s=?",
                      -7, "hello'world");
  ASSERT_TRUE(rows) << rows.error().message;
  ASSERT_TRUE((*rows)->next());
  EXPECT_TRUE((*rows)->isNull(0));
  EXPECT_EQ((*rows)->getInt64(1).value(), -7);
  EXPECT_DOUBLE_EQ((*rows)->getDouble(2).value(), 2.5);
  EXPECT_EQ((*rows)->getString(3).value(), "hello'world");
  EXPECT_FALSE((*rows)->next());

  // Also test ConnectionPool variadic query via DbExecutor
  auto pool_rows = pool.query("SELECT ? + ?, ?", 19, 23, std::string("droplet"));
  ASSERT_TRUE(pool_rows) << pool_rows.error().message;
  ASSERT_TRUE((*pool_rows)->next());
  EXPECT_EQ((*pool_rows)->getInt64(0).value(), 42);
  EXPECT_EQ((*pool_rows)->getString(1).value(), "droplet");
}
}  // namespace
}  // namespace droplet::db
#endif
