# 数据库抽象、通用连接池与 MySQL 8.4 驱动模块 db

## pipeline

`db` 模块为 `droplet` 提供**驱动无关的数据库抽象、通用 RAII 连接池、协程友好 DB 线程池以及 MySQL 8.4（`libmysqlclient`）驱动**。上层业务（如 `llm_gateway`）只需 `#include <droplet/db.h>` 即可操作数据库，不接触任何 `<mysql.h>` 或 `MYSQL*` 细节，且慢查询不会阻塞 `IOManager` 工作线程。完整主链路如下：

1. **驱动工厂创建（`CreateMysqlFactory`）**：
   - 使用 `MysqlConfig` 构造 `DbConnectionFactory::ptr`，并通过 `std::call_once` 完成进程级 `mysql_library_init()`。
2. **协程友好调度（`DbExecutor`）**：
   - `ConnectionPool::execute()` / `query()` 内部通过 `DbExecutor::submit()` 将阻塞数据库调用投递到独立 DB 线程池；
   - 若调用方运行在 `IOManager` 协程内，`DbExecutor::dispatch()` 自动挂起当前协程（`Fiber::YieldToHold`），释放 IO 工作线程去处理其他网络协程；待 DB 线程执行完毕后通过 `iom->addTask(fiber)` 唤醒原协程继续执行；
   - 若调用方运行在普通 OS 线程，则自动退化为 `std::packaged_task` / `std::future` 同步等待。
3. **连接池借出、健康检查与 RAII 归还（`ConnectionPool` + `PooledConnection`）**：
   - `acquire()` 优先从空闲队列取连接；若空闲时长超过 `ping_idle_threshold_ms`，先调用 `ping()` 探活，失效则销毁并重建；
   - 若无空闲连接且 `total < max_size`，先占位再在锁外通过 `factory_->create()` 建连；若已达 `max_size`，则在条件变量上排队等待至多 `acquire_timeout_ms`（超时返回 `DbErrorCode::TIMEOUT`）；
   - 调用方持有独占 RAII 句柄 `PooledConnection`，析构时自动归还：若连接未出错、未残留未提交事务、未超过 `max_lifetime_ms` 且池未关闭，则放回空闲队列并唤醒等待者；否则销毁连接并扣减总连接数。
4. **SQL 执行、预处理与事务（`DbConnection` / `Statement` / `Transaction`）**：
   - 普通 SQL 通过 `execute(sql)` / `query(sql)` 执行；参数化 SQL 通过 `prepare(sql)` + `bindInt64`/`bindUint64`/`bindDouble`/`bindString`/`bindNull`（1-based 索引）防注入执行；
   - `beginTransaction()` 返回 RAII `Transaction`，未显式 `commit()` 离开作用域时析构自动 `rollback()`。

```text
IOManager 协程（不阻塞 IO 线程）
    │ pool->query(sql) / pool->execute(sql)
    ▼
DbExecutor::submit() ──▶ YieldToHold（挂起协程，释放 IO 线程）
    │ 投递至独立 DB 线程池
    ▼
DB Worker 线程（thread_local mysql_thread_init）
    ├── 1. ConnectionPool::acquire()
    │        ├── 有空闲 -> 超过 ping 阈值则 ping()，失败重建
    │        ├── 无空闲 & total < max_size -> 锁外 factory->create()
    │        └── 池满 -> 等待至多 acquire_timeout_ms（超时返回 DbErrorCode::TIMEOUT）
    ├── 2. MysqlConnection / MysqlStatement（libmysqlclient 执行 SQL）
    ├── 3. PooledConnection 析构 -> 健康则归还池并唤醒等待者，脏连接直接销毁
    └── 4. iom->addTask(fiber) ──▶ 唤醒原协程，返回 DbResult<T>（std::expected）
```

---

## 架构

模块对外统一入口为 `include/droplet/db.h`，公开头文件位于 `include/droplet/db/`，MySQL 驱动私有实现下沉于 `src/db/mysql/`（**唯一 `#include <mysql.h>` 的区域**），单元测试位于 `tests/droplet_test/test_db_pool.cc`（离线 Mock）与 `tests/droplet_test/test_mysql.cc`（MySQL 8.4 集成测试）：

```text
droplet/
├── include/droplet/
│   ├── db.h                     # 对外唯一聚合入口
│   └── db/
│       ├── db_error.h           # DbErrorCode、DbError、DbResult<T> = std::expected<T, DbError>
│       ├── db_value.h           # DbValue = std::variant<monostate, int64_t, uint64_t, double, string>
│       ├── db_connection.h      # ResultSet / Statement / Transaction / DbConnection / DbConnectionFactory
│       ├── db_executor.h        # 协程友好专用 DB 线程池 DbExecutor
│       ├── connection_pool.h    # 驱动无关通用连接池 ConnectionPool + RAII PooledConnection
│       └── mysql_factory.h      # MysqlConfig + CreateMysqlFactory()（零 <mysql.h> 泄露）
└── src/db/
    ├── db_executor.cc
    ├── connection_pool.cc
    └── mysql/                   # 受 CMake 开关 DROPLET_WITH_MYSQL 控制
        ├── mysql_connection.h/cc
        ├── mysql_statement.h/cc
        └── mysql_factory.cc
```

### 驱动无关分层

- **抽象层（`db_error.h`、`db_value.h`、`db_connection.h`、`connection_pool.h`、`db_executor.h`）**：完全不依赖任何数据库客户端库，通过 `DbConnectionFactory` 注入驱动实现；未来接入 SQLite / PostgreSQL 只需新增对应驱动目录并实现 `DbConnection` 家族接口即可复用全部连接池、执行器与错误处理基础设施。
- **驱动层（`src/db/mysql/`）**：通过 CMake `option(DROPLET_WITH_MYSQL "Enable MySQL driver via libmysqlclient" ON)` 可选编译，借助 `pkg_check_modules(DROPLET_MYSQLCLIENT REQUIRED IMPORTED_TARGET mysqlclient)` 私有链接 `libmysqlclient`，避免污染下游目标编译依赖。

---

## 优化

### 协程非阻塞卸载与线程初始化解耦（`DbExecutor`）

`libmysqlclient` 底层使用未被 `droplet` hook 的阻塞 `poll()`，直接在 `IOManager` 协程内调用会卡死整个工作线程，且协程跨线程迁移容易遗漏 `mysql_thread_init()`。将阻塞 DB 操作统一卸载至 `DbExecutor` 后：
- `IOManager` 单线程下也能在 DB 慢查询期间并行调度其他网络协程（已由 `DbExecutor.SingleIoThreadCanRunOtherFibersDuringSubmit` 实测验证）；
- `MYSQL*` 仅在固定 DB 线程中访问，配合 `thread_local` 自动调用 `mysql_thread_init()` / `mysql_thread_end()`，生命周期与线程绑定零隐患。

### 连接池锁外建连与脏连接隔离（`ConnectionPool`）

- 扩容建连时先在互斥锁内预占名额（`++total`），**释放锁后再执行耗时的 TCP 握手与 MySQL 认证**；建连失败再回滚计数并唤醒等待者，避免慢建连拖垮并发借还。
- 归还连接时严格检查 `!conn->hasError() && !conn->inTransaction()` 与 `max_lifetime_ms`，任何出错或未提交事务的连接直接销毁，绝不放回池中污染后续查询。

### 预处理结果集 64B 内联缓冲（`MysqlStatement`）

`MysqlStatement::query()` 为每列预分配 64 字节内联缓冲区 `inline_buf[64]`：
- 避免 `buffer_length = 1` 时 `libmysqlclient` 将 `DOUBLE` 等数值列格式化截断（如 `3.25` 被截成 `"3"`）；
- 绝大多数数值列与短字符串一次 `mysql_stmt_fetch()` 即可完整取出，无需二次 `mysql_stmt_fetch_column()` 拷贝；仅当 `truncated == true`（超长文本/BLOB）时按精确 `cell.size` 二次拉取。

---

## db的实现细节

### MySQL 8.4（`libmysqlclient 21.2.46`）适配细节

- **使用 `127.0.0.1` 而非 `localhost`**：Docker 部署 MySQL 8.4 时，填写 `localhost` 会触发 `libmysqlclient` 尝试连接宿主机 Unix Domain Socket 而失败，`MysqlConfig` 默认使用 `"127.0.0.1":3306` 走 TCP。
- **公钥交换（`caching_sha2_password`）**：MySQL 8.4 默认禁用 `mysql_native_password`，在非 TLS 连接下默认开启 `MYSQL_OPT_GET_SERVER_PUBLIC_KEY = true` 保证首次认证顺利完成。
- **MySQL 8.4 C API 兼容**：
  - 不设置已废弃的 `MYSQL_OPT_RECONNECT`（MySQL 8 默认已关闭自动重连，重连策略由 `ConnectionPool` 统一接管）；
  - 使用标准 C++ `bool` 替代已移除的 `my_bool`；
  - 预处理参数绑定在 `MYSQL_VERSION_ID >= 80400` 时自动使用 `mysql_stmt_bind_named_param()`，低版本回退 `mysql_stmt_bind_param()`。

### 统一 `std::expected` 值返回错误处理

遵循 `docs/droplet_summary/exception.md` 决策树，数据库操作属于高频外源性 I/O，全部返回 `DbResult<T> = std::expected<T, DbError>`：
- 断连类原生错误码（`CR_SERVER_GONE_ERROR`、`CR_SERVER_LOST`、`CR_COMMANDS_OUT_OF_SYNC`）会自动将连接标记为 `broken` 并映射为 `DbErrorCode::DISCONNECTED`，确保归还连接池时自动淘汰重建；
- `DbError` 保留 `native_code`、`sqlstate` 与可读 `message`，便于上层业务精准区分唯一键冲突、超时、池满与断连。

### 使用示例

```cpp
#include <droplet/db.h>
#include <droplet/scheduler/iomanager.h>

using namespace droplet::db;

MysqlConfig cfg;
cfg.host = "127.0.0.1";
cfg.port = 3306;
cfg.user = "droplet";
cfg.password = "ranx";
cfg.database = "droplet";

auto executor = std::make_shared<DbExecutor>(4);
ConnectionPool pool(CreateMysqlFactory(cfg), {.max_size = 8}, executor);

// 1. 变参 ? 绑定快捷查询/写入（底层自动走 MYSQL_STMT 预处理，防 SQL 注入；协程内自动挂起）
(void)pool.execute("INSERT INTO users(name, score) VALUES (?, ?)", "alice", 99.5);
if (auto rows = pool.query("SELECT id, name FROM users WHERE score >= ? LIMIT ?", 90.0, 10); rows) {
  while ((*rows)->next()) {
    auto id = (*rows)->getInt64(0);
    auto name = (*rows)->getString(1);
    // ...
  }
}

// 2. 借用独占连接执行预处理语句与 RAII 事务
if (auto conn = pool.acquire(); conn) {
  if (auto tx = (*conn)->beginTransaction(); tx) {
    auto stmt = (*conn)->prepare("INSERT INTO users(name, score) VALUES (?, ?)");
    if (stmt && (*stmt)->bindString(1, "alice") && (*stmt)->bindDouble(2, 99.5)) {
      if ((*stmt)->execute()) {
        (void)(*tx)->commit();  // 未调用 commit() 离开作用域时自动 rollback()
      }
    }
  }
}
```

### 运行测试

```bash
# 1. 离线连接池与协程执行器单元测试（无需 MySQL）
./bin/tests/test_db_pool

# 2. 对接 Docker MySQL 8.4 的实时集成测试
DROPLET_MYSQL_HOST=127.0.0.1 DROPLET_MYSQL_PORT=3306 \
DROPLET_MYSQL_USER=droplet DROPLET_MYSQL_PASS=ranx DROPLET_MYSQL_DB=droplet \
./bin/tests/test_mysql
```

---

## 总结

`db` 模块在 `droplet` 协程框架上构建了**驱动无关、类型安全、协程非阻塞的数据库基础设施**：

- 对外通过 `<droplet/db.h>` 提供统一入口，彻底隐藏 `libmysqlclient` 实现细节；
- 通用 `ConnectionPool`（上限控制、排队超时、空闲探活、RAII 归还、脏连接隔离）+ `DbExecutor`（协程挂起卸载）+ MySQL 8.4 驱动（普通查询、预处理防注入、RAII 事务）全部采用 `std::expected<T, DbError>`；
- 已通过 `test_db_pool`（6/6 PASSED）与真实 Docker MySQL 8.4 `test_mysql`（2/2 PASSED）完整验证。

---

## TODO

- **配置驱动工厂**：将 `etc/droplet.yml` 中的 `mysql.*` 配置段通过 `Config::Lookup` 接入便捷工厂，支持按库名一键构建命名连接池（多数据源管理）。
- **定时空闲连接清理**：将 `ConnectionPool::evictIdle()` 接入 `IOManager::addTimer()` 周期调度，自动回收低峰期多余空闲连接。
- **更多驱动扩展**：基于现有 `DbConnection` / `DbConnectionFactory` 抽象，按需新增 `SQLite`（本地元数据/测试）或 `PostgreSQL` 驱动。
- **MySQL 8 非阻塞原生 API（可选演进）**：若未来存在极高并发 DB 长等待场景，可在保持现有公开 API 不变的前提下，将驱动层演进为 `mysql_real_query_nonblocking` + `IOManager::addEvent(mysql_fd)`。
