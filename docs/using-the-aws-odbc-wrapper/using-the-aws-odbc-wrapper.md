# Using the AWS Advanced ODBC Wrapper

The AWS Advanced ODBC Wrapper leverages community ODBC Drivers and enables support of AWS and Aurora functionalities. It has been tested with the [PostgreSQL ODBC Driver (psqlodbc)](https://github.com/postgresql-interfaces/psqlodbc) for Aurora PostgreSQL, and with both [MySQL Connector/ODBC](https://dev.mysql.com/downloads/connector/odbc/) and [MariaDB Connector/ODBC](https://mariadb.com/downloads/connectors/connectors-data-access/odbc-connector/) for Aurora MySQL. See [Underlying Driver Compatibility](#underlying-driver-compatibility) for details and known limitations.

## Underlying Driver Compatibility

The wrapper delegates all database I/O to an underlying ODBC driver. The following drivers have been tested:

### Aurora PostgreSQL

[psqlodbc](https://github.com/postgresql-interfaces/psqlodbc) is the tested driver for Aurora PostgreSQL. It is validated across the unit, compatibility, and integration test suites and supports all features, including IAM authentication.

### Aurora MySQL

Both [MariaDB Connector/ODBC](https://mariadb.com/downloads/connectors/connectors-data-access/odbc-connector/) and [MySQL Connector/ODBC](https://dev.mysql.com/downloads/connector/odbc/) have been tested against Aurora MySQL. The table below summarizes feature support for each:

| Feature | MariaDB Connector/ODBC | MySQL Connector/ODBC |
|------------------------------------|:----------------------:|:--------------------:|
| Failover | ✅ | ✅ |
| IAM Authentication | ✅ | ❌ |
| Secrets Manager Authentication | ✅ | ✅ |
| Aurora Initial Connection Strategy | ✅ | ✅ |
| Blue/Green Deployments | ✅ | ✅ |
| Custom Endpoint | ✅ | ✅ |
| Read/Write Splitting | ✅ | ✅ |

MariaDB Connector/ODBC is recommended when IAM authentication is required for Aurora MySQL. MySQL Connector/ODBC works for all other scenarios but **does not support IAM authentication** - see the limitation below.

> [!IMPORTANT]\
> **IAM authentication with Aurora MySQL:** MySQL Connector/ODBC has a restricted connection string length. The IAM authentication token causes the connection string to exceed this limit, resulting in a segmentation fault. A fix has been requested upstream ([mysql-connector-odbc#14](https://github.com/mysql/mysql-connector-odbc/pull/14)).
>
> If you need IAM authentication with Aurora MySQL, use one of these alternatives:
> - **MariaDB Connector/ODBC** (recommended) - it is wire-compatible with MySQL/Aurora MySQL, carries the IAM token without hitting the length limit, and is validated for IAM in our integration tests. Because IAM authentication requires the token to be sent over TLS, point `SSLCA` at the [RDS CA bundle](https://truststore.pki.rds.amazonaws.com/global/global-bundle.pem) (e.g. `SSLCA=/path/to/global-bundle.pem`); this enables a verified TLS connection so the token is transmitted securely. Setting `FORCETLS=1` without `SSLCA` fails with a certificate-verification error and is unnecessary when `SSLCA` is set.
> - **AWS Secrets Manager authentication** - use the [Secrets Manager plugin](./plugins/secrets-manager-plugin.md) instead of IAM if you prefer to keep MySQL Connector/ODBC.

When choosing a driver, also confirm your `SSLMode`/TLS settings: IAM authentication requires SSL to be enabled regardless of the underlying driver.

### Aurora DSQL

[psqlodbc](https://github.com/postgresql-interfaces/psqlodbc) is the tested driver for Aurora DSQL. See [Support for Amazon Aurora DSQL](./SupportForAuroraDSQL.md) and the [Aurora DSQL Authentication Plugin](./plugins/aurora-dsql-authentication-plugin.md).

## Using the AWS Advanced ODBC Wrapper with plain RDS databases

It is possible to use the AWS Advanced ODBC Wrapper with plain RDS databases, but individual features may or may not be compatible. For example, failover handling is not compatible with plain RDS databases and the relevant plugins must be disabled. Plugins can be enabled or disabled when specifying the DSN or connection string. Plugin compatibility can be verified in the [plugins table](#list-of-available-plugins).

## Aurora Data Groups and DB Cluster Groups (preview)

[Aurora data groups](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/aurora-data-groups.html) and [database cluster groups for Aurora](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/databaseclustergroups.html) are in preview. The wrapper recognizes their endpoints in `SERVER`:

| Endpoint                                                                                                                                | Format                                                                      |
|-----------------------------------------------------------------------------------------------------------------------------------------|-----------------------------------------------------------------------------|
| [Data group endpoint](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/aurora-data-groups-endpoints.html), writer           | `<data-group-endpoint-name>.<XYZ>.data-group.<region>.rds.amazonaws.com`    |
| Data group endpoint, reader                                                                                                             | `<data-group-endpoint-name>.ro-<XYZ>.data-group.<region>.rds.amazonaws.com` |
| [DB cluster group routing endpoint](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/databaseclustergroups-connecting.html) | `<cluster-group-name>.rw-<XYZ>.db-cluster-group.<region>.rds.amazonaws.com` |

The wrapper also recognizes `<cluster-group-name>.ro-<XYZ>.db-cluster-group.<region>.rds.amazonaws.com`, but at preview a DB cluster group has only the `rw-` routing endpoint.

Neither endpoint leads to a fixed set of DB instances:

- A data group writer endpoint connects like the cluster endpoint of the DB cluster that holds the data group, and a reader endpoint like its reader endpoint. Both follow the data group when it [moves to another DB cluster](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/aurora-data-groups-moving.html). The move ends every open session in the data group's databases with SQLSTATE `57P01`, so reconnect through the data group endpoint.
- A DB cluster group routing endpoint leads to an AWS-managed routing layer, not to a DB instance. The routing layer sends each routed statement to the writer of the member cluster that holds its data.

### Dialect

A routing endpoint gets its own dialect, `AURORA_DB_CLUSTER_GROUP_POSTGRESQL` or `AURORA_DB_CLUSTER_GROUP_MYSQL`, so the wrapper doesn't start a topology monitor for it. Set `DATABASE_DIALECT` when `SERVER` is a custom DNS name for a routing endpoint. See [Aurora DB Cluster Group Routing Endpoints](./SupportForRDSMultiAzDBCluster.md#aurora-db-cluster-group-routing-endpoints).

### Plugins

Plugins that rely on the topology of a DB cluster are not compatible with either endpoint. Behind a data group endpoint, the topology is that of the DB cluster that holds the data group when the connection opens, and its DB instances no longer reach the data group after a move. Behind a routing endpoint, there is no DB instance topology at all. Leave these plugins disabled, as they are by default:

- [Failover Plugin](./plugins/failover-plugin.md) (`ENABLE_CLUSTER_FAILOVER`)
- [Read/Write Splitting Plugin](./plugins/read-write-splitting-plugin.md) (`ENABLE_RW_SPLIT`)
- [Custom Endpoint Plugin](./plugins/custom-endpoint-plugin.md) (`ENABLE_CUSTOM_ENDPOINT`), which applies only to Aurora custom endpoints
- [Blue Green Plugin](./plugins/blue-green-plugin.md) (`ENABLE_BLUE_GREEN`)
- [Limitless Plugin](./plugins/limitless-plugin.md) (`ENABLE_LIMITLESS`), which applies only to Aurora Limitless DB shard group endpoints

The [Aurora Initial Connection Strategy Plugin](./plugins/aurora-initial-connection-strategy-plugin.md) does nothing for these endpoints, because it acts only on Aurora cluster endpoints. The [Simple Read/Write Splitting Plugin](./plugins/simple-read-write-splitting-plugin.md) doesn't use the topology: it switches between the endpoints set in `SRW_WRITE_ENDPOINT` and `SRW_READ_ENDPOINT`. At preview, a DB cluster group has no reader routing endpoint to switch to.

### Authentication

- The [IAM](./plugins/iam-authentication-plugin.md), [ADFS](./plugins/adfs-authentication-plugin.md), [Okta](./plugins/okta-authentication-plugin.md) and [AWS IAM Identity Center (SSO)](./plugins/aws-sso-authentication-plugin.md) Authentication Plugins parse the AWS region from these host names, as they do from other Aurora endpoints, so `REGION` isn't required. Unless `IAM_HOST` is set, they generate the token for the data group endpoint host name in `SERVER`, which is the host name Aurora expects.
- IAM database authentication isn't available yet at the routing endpoint, where router users sign in with a password, so these plugins can't sign in there. Use the [Secrets Manager Plugin](./plugins/secrets-manager-plugin.md) or `UID` and `PWD` at the routing endpoint, or connect to a member cluster's own endpoints to use IAM database authentication. See [IAM database authentication](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/databaseclustergroups-iam.html#databaseclustergroups-iam-db-auth).

For the TLS, character set and client encoding settings that the routing endpoint requires of the underlying driver, see [Drivers, ORMs, and tools](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/databaseclustergroups-drivers-orms.html).

## ODBC Compliance

The AWS Advanced ODBC Wrapper is compliant with the Microsoft ODBC 3.8 specification, ensuring compatibility with existing applications. Internally, the ODBC Wrapper will compute any plugin functionality before loading and passing the actual calls to an underlying driver.

## Logging

Logs are generated for the AWS Advanced ODBC Wrapper as well as the underlying driver. Logs for the AWS Advanced ODBC Wrapper are saved in the user's `temp` directory under the folder `aws-odbc-wrapper`. For configuring the underlying ODBC driver, please refer to the individual driver's documentation.

## AWS Advanced ODBC Wrapper Parameters

These parameters are applicable to any instance of the AWS Advanced ODBC Wrapper.

| Parameter           | Type     | Required                              | Description                                                                                                                                                                                                                                                                             | Default Value |
|---------------------|----------|---------------------------------------|-----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|---------------|
| `SERVER`            | `String` | No                                    | Server/Host of the database. If using a Base DSN, and the DSN has a field covering `SERVER` then this value is not required for the ODBC Wrapper.                                                                                                                                       | `nil`         |
| `PORT`              | `Number` | No                                    | Port of the database. If using a Base DSN, and the DSN has a field covering `PORT` then this value is not required for the ODBC Wrapper.                                                                                                                                                | `nil`         |
| `DATABASE`          | `String` | No                                    | Name of database to connect to. If using a Base DSN, and the DSN has a field covering `DATABASE` then this value is not required for the ODBC Wrapper.                                                                                                                                  | `nil`         |
| `UID`               | `String` | No                                    | Username to authenticate to database to. This value is not required to be set if using an alternative authentication plugin such as Secrets Manager Authentication or if using a Base DSN, and the DSN has a field covering `UID` then this value is not required for the ODBC Wrapper. | `nil`         |
| `PWD`               | `String` | No                                    | Password to authenticate to database to. This value is not required to be set if using an alternative authentication plugin such as Secrets Manager Authentication or if using a Base DSN, and the DSN has a field covering `PWD` then this value is not required for the ODBC Wrapper. | `nil`         |
| `BASE_DSN`          | `String` | Yes (unless BASE_DRIVER is specified) | Name of an existing DSN to use for additional value pairs. Usually a DSN pointing to the underlying driver. See the Sample DSN Configuration section below.                                                                                                                             | `nil`         |
| `BASE_DRIVER`       | `String` | Yes (unless BASE_DSN is specified)    | Path to an underlying driver to make ODBC calls to. This is not required if the Base DSN is configured and points to an underlying ODBC driver. See the Sample DSN Configuration section below.                                                                                         | `nil`         |
| `BASE_CONN` / `nil` | `String` | No                                    | A connection string to specify underlying driver specific options and additional settings.                                                                                                                                                                                              | `nil`         |
| `DSN_ONLY_OUTPUT`   | `Boolean`| No                                    | When enabled (`1`), `SQLDriverConnect` returns only the DSN name (`DSN=<name>`) in the output connection string instead of the expanded connection attributes. The connection is still authenticated and validated internally; this prevents credentials from being exposed in the returned connection string. Requires a `DSN` to be specified. | `0`           |

### Connection String Values Containing Special Characters

Connection string attributes are separated by `;`, so a value that contains a semicolon (for example a password) must be enclosed in curly braces, as described in the [ODBC connection string grammar](https://learn.microsoft.com/en-us/sql/odbc/reference/syntax/sqldriverconnect-function):

```
DRIVER={AWS Advanced ODBC Wrapper Unicode};SERVER=db.cluster-xyz.us-east-2.rds.amazonaws.com;UID=jane_doe;PWD={pa;ss=word}
```

Inside a braced value, a literal closing brace is written twice: `PWD={pa}}ssword}` is the password `pa}ssword`. A value that is not enclosed in braces ends at the next `;`. A connection string with an unclosed brace, or with text between a closing brace and the next `;`, is rejected.

The wrapper passes each value to the underlying driver as it is written, braces included, so write a value the way the underlying driver expects it. The same applies to the value of `BASE_CONN`, which is a connection string:

| The password contains                  | psqlODBC                                                                  | MySQL Connector/ODBC                                        |
|----------------------------------------|---------------------------------------------------------------------------|-------------------------------------------------------------|
| `+`, or `%` followed by two hex digits | Enclose it in braces (`PWD={a+b}`), otherwise psqlODBC URL-decodes it    | No change needed                                            |
| `;`, or starts with `{`                | Enclose it in braces, writing each `}` twice                             | Enclose it in braces, writing each `}` twice                |
| `}}`                                   | No change needed                                                          | 8.0.30 and later: enclose it in braces, writing each `}` twice |

The output connection string returned by `SQLDriverConnect` keeps the braces the application wrote, and encloses other values in braces when they contain `;` or start with `{`.

#### Values Stored in a DSN

A value stored in a DSN is passed to the underlying driver as it is stored, enclosed in braces only when it contains `;` or starts with `{`, so curly braces stored in a DSN are part of the value. psqlODBC URL-decodes such a password like a password that is not enclosed in braces in a connection string, so with psqlODBC write `+` as `%2B` and `%` as `%25` in a stored password.

#### Credentials Supplied by the Wrapper

Authentication tokens (IAM, ADFS, Okta and AWS IAM Identity Center), passwords retrieved from Secrets Manager and the password passed to `SQLConnect` are enclosed in curly braces, so the underlying driver uses them as they are. MySQL Connector/ODBC 8.0.29 and earlier end a braced value at the first `}`, so a Secrets Manager or `SQLConnect` password containing `}` requires MySQL Connector/ODBC 8.0.30 or later.

## Sample DSN Configuration

There are several ways to configure the DSN when connecting to a PostgreSQL database using the AWS Advanced ODBC Wrapper and the [psqlodbc PostgreSQL ODBC Driver](https://github.com/postgresql-interfaces/psqlodbc), you can use either the BASE_DSN or the BASE_DRIVER

### Using the BASE_DSN

This is useful if you want to add [psqlodbc-specific configuration](https://odbc.postgresql.org/docs/config.html).

Example 1 below configures the database credentials in the BASE_DSN.

```bash
[ODBC Data Sources]
aws-odbc-wrapper-a = AWS Advanced ODBC Wrapper Ansi
psqlodbc = PostgreSQL ODBC Driver

[aws-odbc-wrapper-a]
Driver          = AWS Advanced ODBC Wrapper Ansi
SERVER          = database-cluster-name.cluster-XYZ.us-west-1.rds.amazonaws.com
DATABASE        = my-database-name
BASE_DSN        = psqlodbc

[psqlodbc]
Driver          = path-to\psqlodbca.dylib
UID             = username
PWD             = password
SSLMODE         = require
```

Example 2 below configures the database credentials directly in the ODBC wrapper DSN.

```bash
[ODBC Data Sources]
aws-odbc-wrapper-a = AWS Advanced ODBC Wrapper Ansi
psqlodbc = PostgreSQL ODBC Driver

[aws-odbc-wrapper-a]
Driver          = AWS Advanced ODBC Wrapper Ansi
SERVER          = database-cluster-name.cluster-XYZ.us-west-1.rds.amazonaws.com
DATABASE        = my-database-name
UID             = username
PWD             = password
BASE_DSN        = psqlodbc

[psqlodbc]
Driver          = path-to\psqlodbca.dylib
SSLMODE         = require
```

### Using the BASE_DRIVER

This is useful if you don't have any [psqlodbc-specific configuration](https://odbc.postgresql.org/docs/config.html).

```bash
[ODBC Data Sources]
aws-odbc-wrapper-a = AWS Advanced ODBC Wrapper Ansi

[aws-odbc-wrapper-a]
Driver          = AWS Advanced ODBC Wrapper Ansi
UID             = username
PWD             = password
SERVER          = database-cluster-name.cluster-XYZ.us-west-1.rds.amazonaws.com
DATABASE        = my-database-name
BASE_DRIVER     = path-to\psqlodbca.dylib
```

## Plugins

The AWS Advanced ODBC Wrapper uses plugins to execute ODBC methods. You can think of a plugin as an extensible code module that adds extra logic around any ODBC method calls. The AWS Advanced ODBC Wrapper has a number of [built-in plugins](#list-of-available-plugins) available for use.

### List of Available Plugins

The AWS Advanced ODBC Wrapper has several built-in plugins that are available to use. Please visit the individual plugin page for more details.

| Plugin Name                                                                                         | Database Compatibility           | Driver Compatibility           | Description                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      |
|-----------------------------------------------------------------------------------------------------|----------------------------------|--------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| [ADFS Authentication](./plugins/adfs-authentication-plugin.md)                                      | Aurora                           | psqlodbc                       | Enables users to authenticate using Federated Identity and then connect to their Amazon Aurora Cluster using AWS Identity and Access Management (IAM).                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           |
| [AWS IAM Identity Center (SSO) Authentication](./plugins/aws-sso-authentication-plugin.md)          | Aurora, RDS Multi-AZ DB Cluster  | psqlodbc                       | Enables users to authenticate through AWS IAM Identity Center (SSO) via an in-driver browser login (no AWS CLI required) and then connect to their database using AWS Identity and Access Management (IAM).                                                                                                                                                                                                                                                                                                                                                                                                                                                      |
| [Aurora DSQL Authentication](./plugins/aurora-dsql-authentication-plugin.md)                        | Aurora DSQL                      | psqlodbc                       | Enables users to connect to their Amazon Aurora DSQL clusters using AWS Identity and Access Management (IAM).                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    |
| [Aurora Initial Connection Strategy Plugin](./plugins/aurora-initial-connection-strategy-plugin.md) | Aurora                           | psqlodbc, MySQL Connector/ODBC | Allows users to configure their initial connection strategy to reader cluster endpoints. Prevents incorrectly opening a new connection to an old writer node when DNS records have not yet updated after a recent failover event. <br><br> This plugin is **strongly** suggested when using cluster writer endpoint, cluster reader endpoint or global database endpoint in the connection string. <br><br> :warning:**Note:** Contrary to the failover plugin, the initial connection strategy plugin doesn't implement failover support itself. It helps to eliminate opening wrong connections to an old writer instance after cluster failover is completed. |
| [Blue Green Plugin](./plugins/blue-green-plugin.md)                                                 | Aurora                           | psqlodbc, MySQL Connector/ODBC | Enables blue green support for reduced downtime during switchovers.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| [Custom Endpoint Plugin](./plugins/custom-endpoint-plugin.md)                                       | Aurora                           | psqlodbc, MySQL Connector/ODBC | Enables custom endpoint support.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 |
| [Failover Plugin](./plugins/failover-plugin.md)                                                     | Aurora, RDS Multi-AZ DB Cluster  | psqlodbc, MySQL Connector/ODBC | Enables the failover functionality supported by Amazon Aurora and RDS Multi-AZ clusters. Prevents opening wrong connections to the old writer node due to stale DNS after a failover event.                                                                                                                                                                                                                                                                                                                                                                                                                                                                      |
| [IAM Authentication](./plugins/iam-authentication-plugin.md)                                        | Aurora, RDS Multi-AZ DB Cluster  | psqlodbc                       | Enables users to connect to their Amazon Aurora clusters using AWS Identity and Access Management (IAM).                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         |
| [Limitless Plugin](./plugins/limitless-plugin.md)                                                   | Aurora                           | psqlodbc, MySQL Connector/ODBC | Enables client-side load-balancing of Transaction Routers on Amazon Aurora Limitless Databases.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  |
| [Okta Authentication](./plugins/okta-authentication-plugin.md)                                      | Aurora, RDS Multi-AZ DB Cluster  | psqlodbc                       | Enables users to authenticate using Okta's Federated Identity and then connect to their Amazon Aurora Cluster using AWS Identity and Access Management (IAM).                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    |
| [Read/Write Splitting Plugin](./plugins/read-write-splitting-plugin.md)                             | Aurora                           | psqlodbc, MySQL Connector/ODBC | Enables switching between writer and reader instances based on the connection's read-only attribute, using the cluster topology to select reader hosts.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| [Secrets Manager Authentication](./plugins/secrets-manager-plugin.md)                               | Aurora, RDS Multi-AZ DB Cluster  | psqlodbc, MySQL Connector/ODBC | Enables fetching database credentials from the AWS Secrets Manager service.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      |
| [Simple Read/Write Splitting Plugin](./plugins/simple-read-write-splitting-plugin.md)               | Aurora, RDS  Multi-AZ DB Cluster | psqlodbc, MySQL Connector/ODBC | Enables switching between user-specified writer and reader endpoints based on the connection's read-only attribute, without relying on cluster topology.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         |
