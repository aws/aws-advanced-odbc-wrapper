## Connection Lifetime Plugin for the AWS Advanced ODBC Wrapper

The Connection Lifetime Plugin limits how long the AWS Advanced ODBC Wrapper keeps using one physical connection, the connection the underlying driver holds to the database. Once a connection is `CONNECTION_LIFETIME_MS` old, the next statement that would run on it does not run: the plugin first replaces the connection with a new one (`RECONNECT`), or closes it (`CONNECTION_LIFETIME_ACTION=CLOSE`), and the statement fails with an error the application can recognize. The plugin never acts while a transaction is open.

The plugin is off unless `ENABLE_CONNECTION_LIFETIME=1` is set.

### Use Cases

#### Aurora DB Cluster Group Routing Endpoints

The routing layer behind the routing endpoint of a [database cluster group for Aurora](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/databaseclustergroups.html), `<cluster-group-name>.rw-<XYZ>.db-cluster-group.<region>.rds.amazonaws.com`, closes every client connection 12 hours after it opened, even a connection in steady use. A connection also stays on the router it opened on, so only new connections reach routers that the routing layer adds as it scales. AWS recommends retiring connections well before the 12-hour limit, for example after 30 minutes, so that they pick up changes in the routing layer and in the member clusters. See [Managing connections](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/databaseclustergroups-connection-management.html).

The plugin enforces that limit for applications that keep connections open outside a pool, or whose pool cannot limit a connection's age, such as the Windows Driver Manager's connection pool (see [Driver Manager Connection Pooling](#driver-manager-connection-pooling)):

```
DRIVER={AWS Advanced ODBC Wrapper Unicode};SERVER=<cluster-group-name>.rw-<XYZ>.db-cluster-group.<region>.rds.amazonaws.com;DATABASE=database;BASE_DRIVER=<path to the underlying driver>;RDS_AUTH_TYPE=SECRETS_MANAGER;SECRET_ID=<secret>;ENABLE_CONNECTION_LIFETIME=1;CONNECTION_LIFETIME_MS=1800000;
```

The plugin applies the same lifetime to every connection and adds no jitter, so connections opened together expire together and are replaced together. When many connections open at the same time, such as when an application starts, prefer a connection pool whose maximum connection lifetime adds jitter, or stagger the connections, because the routing layer can reject bursts of new connections.

The routing endpoint does not expose an instance topology, so plugins that rely on one, such as the [Failover Plugin](./failover-plugin.md), the [Read/Write Splitting Plugin](./read-write-splitting-plugin.md) and the [Aurora Initial Connection Strategy Plugin](./aurora-initial-connection-strategy-plugin.md), have nothing to act on there. IAM database authentication is not available at the routing endpoint yet; router users sign in with a password, which the [Secrets Manager Plugin](./secrets-manager-plugin.md) can supply. See [Limitations and considerations for database cluster groups for Aurora](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/databaseclustergroups-limitations.html).

### Enabling the Connection Lifetime Plugin

1. Set `ENABLE_CONNECTION_LIFETIME` to `1`.
1. Set `CONNECTION_LIFETIME_MS` to the most milliseconds a connection is used for. It is required when the plugin is enabled.
1. Optionally, set `CONNECTION_LIFETIME_ACTION` to `CLOSE`.

In the Windows DSN setup dialog, the settings are on the **Connection Lifetime** tab.

### Connection Lifetime Plugin Parameters

| Field                      | Connection Option Key        | Value                                                                                                                                                                                                                          | Default Value | Sample Value |
|----------------------------|------------------------------|--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|---------------|--------------|
| Enable Connection Lifetime | `ENABLE_CONNECTION_LIFETIME` | Set to `1` to enable the Connection Lifetime Plugin.                                                                                                                                                                           | `0`           | `1`          |
| Connection Lifetime (ms)   | `CONNECTION_LIFETIME_MS`     | How long, in milliseconds, a physical connection is used before the plugin acts on it. Required when the plugin is enabled. An integer from `1` to `2147483647`; any other value fails the connection with SQLSTATE `01S00`. | nil           | `1800000`    |
| Action at End of Lifetime  | `CONNECTION_LIFETIME_ACTION` | What the plugin does with a connection that reached its lifetime: `RECONNECT` replaces it with a new connection, `CLOSE` closes it. Not case sensitive; any other value fails the connection with SQLSTATE `01S00`.            | `RECONNECT`   | `CLOSE`      |

`MAX_CONNECTION_LIFETIME` is a different option, for Amazon Aurora DSQL only. It reports a connection that reached its age as dead, so that a driver manager's pool replaces it, and never closes or replaces the connection itself. See [60-Minute Connection Limit](../SupportForAuroraDSQL.md#60-minute-connection-limit).

### How the Lifetime Is Measured

The lifetime of a connection starts when the wrapper starts opening it, and the plugin compares its age with `CONNECTION_LIFETIME_MS` before each statement; a connection exactly `CONNECTION_LIFETIME_MS` old has reached it. A connection that the plugin or the [Failover Plugin](./failover-plugin.md) opens to replace another one starts a new lifetime, as does a connection that the application opens on the same handle after `SQLDisconnect`. The age counts time the computer spends asleep.

The plugin checks the connection that runs the statement. With the [Read/Write Splitting Plugin](./read-write-splitting-plugin.md) or the [Simple Read/Write Splitting Plugin](./simple-read-write-splitting-plugin.md), each writer or reader connection has a lifetime of its own, counted from when it was opened. Connections that the wrapper opens for itself, such as topology monitoring connections, are never retired.

### Which Calls Are Checked

The plugin checks the connection before `SQLExecute` and `SQLExecDirect`, the calls that run a statement through the wrapper's plugins. Other calls keep using the connection even after it reached its lifetime, until one of those two runs. They include `SQLPrepare`, the catalog functions such as `SQLTables` and `SQLColumns`, `SQLFetch` and the other calls that read results, `SQLMoreResults`, `SQLParamData` and `SQLPutData`, `SQLEndTran`, `SQLGetInfo`, and getting or setting connection and statement attributes. A result set being read is therefore never cut short, but a connection that runs only catalog functions is never retired.

### Transactions

The plugin does not act while a transaction is open: the statement runs on the expired connection, and the first statement after the transaction ends acts instead. A transaction is open when the application started one with a statement such as `BEGIN` or `START TRANSACTION`, or, in manual-commit mode (`SQL_ATTR_AUTOCOMMIT` set to `SQL_AUTOCOMMIT_OFF`), from the time the connection opens or a statement runs until `SQLEndTran`, or a `COMMIT` or `ROLLBACK` statement, ends the transaction. An application in manual-commit mode that never ends a transaction never has its connection retired.

### RECONNECT

`RECONNECT` opens a new connection to the host the application configured, the `SERVER` and `PORT` of the handle's first connection, not the instance that the connection ended up on through failover or the Aurora Initial Connection Strategy Plugin. The new connection is opened through all the enabled plugins, so authentication plugins sign a new token or read the secret again. The connection attributes the application set, such as `SQL_ATTR_AUTOCOMMIT`, are applied to the new connection.

When the new connection opens, the plugin closes the expired connection, frees the underlying statements and descriptors that belong to it, and fails the statement with SQLSTATE `08S02`, as after a successful failover, with the message `The active connection has changed because it reached its maximum lifetime (CONNECTION_LIFETIME_MS=<value>). The statement was not run. ...`. Session state set on the expired connection, such as temporary tables and session variables, is lost. Restore the session state if required, then run the statement again. `SQLExecDirect` and `SQLExecute` on the application's statement handles allocate new underlying statements; a statement prepared with `SQLPrepare` must be prepared again on a newly allocated statement handle, as after a failover.

When the new connection cannot be opened, the statement fails with SQLSTATE `08001` and a message that includes the cause, for example `... and a new connection could not be opened: [28000] password authentication failed ...`. The expired connection stays in use, and the next statement tries to replace it again.

### CLOSE

`CLOSE` closes the expired connection, frees the underlying statements and descriptors that belong to it, and fails the statement with SQLSTATE `08003` (connection not open). The handle stays allocated and connected as far as the application and its driver manager are concerned:

- `SQLExecute` and `SQLExecDirect` keep failing with SQLSTATE `08003`.
- Other calls that need the underlying connection or statement fail, most with `SQL_INVALID_HANDLE`, as after a failed failover.
- `SQLGetConnectAttr(SQL_ATTR_CONNECTION_DEAD)` returns `SQL_CD_TRUE`.
- `SQLDisconnect` succeeds. The application can then connect the handle again, which opens a new connection, or free it.

### Driver Manager Connection Pooling

The Windows Driver Manager and unixODBC can keep connections open in a pool after the application calls `SQLDisconnect`, and hand them to a later `SQLConnect` or `SQLDriverConnect` with the same connection string. The wrapper does not see that the application disconnected, so a pooled connection's lifetime keeps running while it is in the pool and while different parts of the application use it. Both pools close a connection that stays in the pool unused for the pool timeout (`CPTimeout`). The Windows Driver Manager's pool does not limit how long a connection is used; for unixODBC, see the pooling options of the version in use.

- With `RECONNECT`, a pooled connection that reached its lifetime is replaced when the next statement runs on it, and that statement fails with `08S02`.
- With `CLOSE`, the statement fails with `08003`. After the application disconnects, a driver manager that checks `SQL_ATTR_CONNECTION_DEAD` before reusing a pooled connection discards it instead of handing it out again.

Either way, the first statement after a connection reaches its lifetime fails. The plugin does not report a connection that reached its lifetime but is still open as dead.

### Underlying Driver and Server Options

psqlODBC and MySQL Connector/ODBC have no option that limits how long a connection is used. Their timeouts, and server settings such as PostgreSQL's `idle_session_timeout` and MySQL's `wait_timeout`, close only connections that are idle, which does not retire a connection in steady use.

### Plugin Order

When a statement runs, the [OCC Retry Plugin](./occ-retry-plugin.md), the [Blue Green Plugin](./blue-green-plugin.md), the [Custom Endpoint Plugin](./custom-endpoint-plugin.md), the read/write splitting plugins and the [Aurora Initial Connection Strategy Plugin](./aurora-initial-connection-strategy-plugin.md) see it before this plugin does, and the [Failover Plugin](./failover-plugin.md) sees it after:

- The errors the plugin returns never start a failover, and a connection the Failover Plugin opens starts a new lifetime.
- The plugin checks the connection the read/write splitting plugins chose for the statement.
- A replacement connection is opened through all the enabled plugins, including authentication and blue/green connection routing.
