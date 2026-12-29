# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added

- Recognition of Aurora data group endpoints and Aurora DB cluster group routing endpoints, both in preview. The IAM, ADFS, Okta and AWS IAM Identity Center Authentication Plugins now parse the AWS region from these host names, so `REGION` is no longer required with them. Plugins that rely on the cluster topology are not compatible with these endpoints, and IAM database authentication is not available yet at the routing endpoint. See [Aurora Data Groups and DB Cluster Groups](https://github.com/aws/aws-advanced-odbc-wrapper/blob/main/docs/using-the-aws-odbc-wrapper/using-the-aws-odbc-wrapper.md#aurora-data-groups-and-db-cluster-groups-preview)
- Dialects for Aurora DB cluster group routing endpoints, `AURORA_DB_CLUSTER_GROUP_POSTGRESQL` and `AURORA_DB_CLUSTER_GROUP_MYSQL`. The wrapper selects them when `SERVER` is a routing endpoint (`.rw-` or `.ro-` under `.db-cluster-group.`) and the base driver is psqlODBC or MySQL Connector/ODBC, and `DATABASE_DIALECT` selects them for a custom DNS name. A routing endpoint has no instance topology, so the wrapper no longer starts a topology monitor or runs dialect detection queries for it, and the Failover Plugin returns a network error at once instead of trying to fail over, which took until `FAILOVER_TIMEOUT` in `STRICT_WRITER` mode. The Windows DSN setup dialog lists both dialects. See [Aurora DB Cluster Group Routing Endpoints](https://github.com/aws/aws-advanced-odbc-wrapper/blob/main/docs/using-the-aws-odbc-wrapper/SupportForRDSMultiAzDBCluster.md#aurora-db-cluster-group-routing-endpoints)

### Changed

- **Breaking:** Connection strings are now parsed according to the ODBC connection string grammar. A value enclosed in curly braces may contain `;` and `=`, and a literal `}` inside it is written `}}`. Values passed on to the underlying driver keep the braces the application wrote, as before. A connection string passed to `SQLDriverConnect` with an unclosed brace, or with text between a closing brace and the next `;`, is now rejected with SQLSTATE `08001`. See [Connection String Values Containing Special Characters](https://github.com/aws/aws-advanced-odbc-wrapper/blob/main/docs/using-the-aws-odbc-wrapper/using-the-aws-odbc-wrapper.md#connection-string-values-containing-special-characters)
- **Breaking:** For the attributes the wrapper reads itself, such as `IDP_USERNAME`, `IDP_PASSWORD`, `SECRET_ID`, `CLUSTER_ID` or `BASE_DSN`, curly braces around a value in a connection string are no longer part of the value: `IDP_PASSWORD={secret}` is now the password `secret`, previously `{secret}`. A value that starts with `{` must itself be enclosed in braces, writing each `}` twice: `IDP_PASSWORD={{secret}}}` is the password `{secret}`
- **Breaking:** A password passed to `SQLConnect` or retrieved from Secrets Manager is now used as is: the wrapper encloses it in curly braces, so psqlODBC no longer URL-decodes it. A password URL-encoded to work around that decoding must now be passed, or stored in the secret, unencoded
- **Breaking:** A password containing `}` that is passed to `SQLConnect` or retrieved from Secrets Manager now requires MySQL Connector/ODBC 8.0.30 or later, because MySQL Connector/ODBC 8.0.29 and earlier end a braced value at the first `}`
- **Breaking:** Curly braces in a value stored in a DSN, including a value entered in the Windows DSN setup dialog, are now part of the value. The wrapper passes a DSN value to the underlying driver as stored and encloses it in braces only when it contains `;` or starts with `{`, so a stored `PWD={secret}` is now the password `{secret}`. Previously the value was passed without added braces and the underlying driver removed the stored ones
- **Breaking:** A connection with `EXTRA_URL_ENCODE=1` now returns `SQL_SUCCESS_WITH_INFO` with SQLSTATE `01S00` instead of `SQL_SUCCESS`. Applications that accept only `SQL_SUCCESS` from `SQLConnect` or `SQLDriverConnect` must remove the attribute from the connection string or DSN. See Deprecated
- **Breaking:** The output connection string of `SQLDriverConnect` encloses a value in curly braces when the application enclosed it, or when the value contains `;` or starts with `{`, and writes each `}` in a braced value twice: a DSN value stored as `{x}` is returned as `{{x}}}`. Applications that parse the output connection string must read braced values according to the ODBC connection string grammar
- **Breaking:** The cluster ID is no longer derived from the host when `CLUSTER_ID` is not set, it defaults to `1`. Applications that connect to a single cluster need no changes. Applications that connect to more than one cluster, including through several DSNs in one process, must set a distinct `CLUSTER_ID` for each cluster, otherwise the clusters share one topology cache and failover can connect to an instance of the wrong cluster. The Limitless Plugin now also shares router monitors by `CLUSTER_ID` instead of by host. See [Understanding the CLUSTER_ID Parameter](https://github.com/aws/aws-advanced-odbc-wrapper/blob/main/docs/using-the-aws-odbc-wrapper/cluster-id.md)
- Removed the ICU dependency. UTF-8/UTF-16/UTF-32 conversion is now done in-house (`driver/util/utf_conversion.h`), so the driver no longer needs `libicu` installed or shipped; malformed input is replaced with U+FFFD. Connection string keys and option values are now upper-cased for ASCII characters only

### Deprecated

- `EXTRA_URL_ENCODE` is deprecated and ignored. Authentication tokens are now enclosed in curly braces in the connection string passed to the underlying driver, so psqlODBC no longer URL-decodes them and they no longer need to be pre-encoded. The attribute is still accepted, but a connection with `EXTRA_URL_ENCODE=1` returns `SQL_SUCCESS_WITH_INFO` with SQLSTATE `01S00` naming the attribute. The checkbox is removed from the Windows DSN setup dialog, and saving a DSN in the dialog removes the attribute

### Fixed

- The ADFS and Okta Authentication Plugins now cache SAML credentials per IdP configuration instead of per role ARN. Connections opened at the same time with the same IdP configuration and no cached credentials now sign in once and share the result, and connections with a different IdP configuration no longer wait for that sign-in to finish [(PR #213)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/213)
- Authentication tokens are now cached per set of AWS credentials as well as per server, region, port and database user. A process that connects as the same database user under more than one set of credentials no longer reuses a token generated from another set [(PR #217)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/217)
- Failover and host selection through a custom endpoint now stay limited to the custom endpoint's members after 15 minutes without a host selection. The member list expired and was not published again until the custom endpoint changed, so a later failover could connect to any instance of the cluster
- Custom endpoint member lists are now tracked per custom endpoint instead of per cluster ID. Connections with the same `CLUSTER_ID` through different custom endpoints, or through a custom endpoint and another endpoint of the cluster, no longer restrict failover to each other's instances, and member list changes keep reaching open connections after the connection that started monitoring the endpoint closes
- Passwords containing `%` or `+` that are passed to `SQLConnect` or retrieved from Secrets Manager are no longer corrupted by psqlODBC's URL-decoding, and IAM, ADFS, Okta and AWS IAM Identity Center authentication tokens no longer need `EXTRA_URL_ENCODE` with psqlODBC
- Values containing `;`, such as passwords, are no longer truncated or split into another attribute. This applies to values enclosed in curly braces in a connection string or in `BASE_CONN`, values stored in a DSN, passwords passed to `SQLConnect` and passwords retrieved from Secrets Manager
- Underlying driver names enclosed in curly braces in a connection string (`BASE_DRIVER={PostgreSQL Unicode}`) now resolve instead of failing to load
- Passwords enclosed in curly braces (`PWD`, `IDP_PASSWORD`) are now fully redacted in logs. Previously the part after a `;` inside the braces was logged
- Debug builds no longer log the generated IAM authentication token [(PR #167)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/167)
- `SQLGetInfo(SQL_DRIVER_VER)` now reports the real wrapper version instead of a hardcoded `1.0.0`
- Discovery of the `odbcinst`/`iodbcinst` library on macOS and Linux, which ignored the configured `ODBC_ROOT`
- The ANSI static library is now compiled with `SQL_NOUNICODEMAP`, matching the ANSI shared library
- Freeing the last connection that uses a custom endpoint monitor no longer blocks until the monitor's refresh interval, or its 5-minute back-off after an authorization failure, including while the monitor waits to retry after an error
- Writer failover reconnecting to the old writer, now a reader, and failing with `08S01` when it started just after the `IGNORE_TOPOLOGY_REQUEST_MS` window ended. The initial connection no longer starts that window, writer failover retries until `FAILOVER_TIMEOUT_MS`, and a failed writer failover no longer stays connected to a reader

## [1.3.1] - 2026-09-08

### Fixed

- Resolution of logical driver names in `odbcinst.ini`, preventing failures to load the underlying driver [(PR #160)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/160)
- Validation of numeric connection attribute parsing [(PR #162)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/162)
- IAM token generation now signs with the database region instead of the SSO region for cross-region AWS IAM Identity Center (SSO) authentication [(PR #168)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/168)

## [1.3.0] - 2026-07-30

### Added

- [AWS IAM Identity Center (SSO) Authentication Plugin](https://github.com/aws/aws-advanced-odbc-wrapper/blob/main/docs/using-the-aws-odbc-wrapper/plugins/aws-sso-authentication-plugin.md) [(PR #151)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/151)
- [Browser-Based SAML (Passwordless) Mode for the Okta Authentication Plugin](https://github.com/aws/aws-advanced-odbc-wrapper/blob/main/docs/using-the-aws-odbc-wrapper/plugins/okta-authentication-plugin.md#additional-okta-setup-for-browser-mode-passwordless) [(PR #154)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/154)
- Support for selecting a named AWS profile with the [AWS_PROFILE connection option](https://github.com/aws/aws-advanced-odbc-wrapper/blob/main/docs/using-the-aws-odbc-wrapper/plugins/iam-authentication-plugin.md) [(PR #150)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/150)

### Fixed

- Segmentation faults from invalid ODBC handles and monitor thread races [(PR #157)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/157)
- Schema-qualified internal SQL queries for Blue/Green detection [(PR #158)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/158)

## [1.2.0] - 2026-06-16

### Added

- Support for [Aurora MySQL](https://github.com/aws/aws-advanced-odbc-wrapper/blob/main/docs/using-the-aws-odbc-wrapper/using-the-aws-odbc-wrapper.md#aurora-mysql)
- Support for [Amazon RDS Multi-AZ DB Clusters](https://github.com/aws/aws-advanced-odbc-wrapper/blob/main/docs/using-the-aws-odbc-wrapper/SupportForRDSMultiAzDBCluster.md) [(PR #141)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/141)
- [Read/Write Splitting Plugin](https://github.com/aws/aws-advanced-odbc-wrapper/blob/main/docs/using-the-aws-odbc-wrapper/plugins/read-write-splitting-plugin.md) and [Simple Read/Write Splitting Plugin](https://github.com/aws/aws-advanced-odbc-wrapper/blob/main/docs/using-the-aws-odbc-wrapper/plugins/simple-read-write-splitting-plugin.md) [(PR #107)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/107)
- [Blue/Green Deployment Support](https://github.com/aws/aws-advanced-odbc-wrapper/blob/main/docs/using-the-aws-odbc-wrapper/plugins/blue-green-plugin.md) [(PR #101)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/101)
- [Aurora Initial Connection Strategy Plugin](https://github.com/aws/aws-advanced-odbc-wrapper/blob/main/docs/using-the-aws-odbc-wrapper/plugins/aurora-initial-connection-strategy-plugin.md) [(PR #100)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/100)
- MacOS Releases Signed and Notarized [(PR #96)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/96)
- [Flag to Return DSN-Name Only](https://github.com/aws/aws-advanced-odbc-wrapper/pull/142) in SQLDriverConnect [(PR #142)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/142)

### Fixed

- Proper lifetime of the monitor DBC handle [(PR #133)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/133)
- Cluster topology monitor incorrectly running plugins [(PR #130)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/130)
- Improved SQLWCHAR encoding to support iODBC and unixODBC  [(PR #94)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/94)

## [1.1.0] - 2026-03-09

### Added

- 2FA for Okta Authentication Plugin [(PR #72)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/72)
- Ability to specify the username and password keys for Secret Manager Plugin [(PR #84)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/84)
- AWS Custom Endpoint Plugin [(PR #82)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/82)

### Fixed

- Aliased keywords for Server, Username, Password from base DSNs preventing authentication plugins from functioning properly [(PR #76)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/76)
- ODBC Data Source Administrator GUI Deadlocks when testing connections [(PR #83)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/83)
- Incorrect deletions of Limitless and cluster topology monitors [(PR #81)](https://github.com/aws/aws-advanced-odbc-wrapper/pull/81)

## [1.0.0] - 2025-11-25

The Amazon Web Services (AWS) Advanced ODBC Wrapper allows an application to take advantage of AWS authentication, failover feature of the clustered Aurora databases, and provides support for Aurora Limitless databases.

### Added

- Support for PostgreSQL
- AWS IAM Authentication Connection Plugin
- AWS Secrets Manager Authentication Connection Plugin
- AWS Federated Authentication with OKTA and ADFS Connection Plugins
- Limitless Connection Plugin
- Failover Connection Plugin

[1.3.1]: https://github.com/aws/aws-advanced-odbc-wrapper/compare/1.3.0...1.3.1
[1.3.0]: https://github.com/aws/aws-advanced-odbc-wrapper/compare/1.2.0...1.3.0
[1.2.0]: https://github.com/aws/aws-advanced-odbc-wrapper/compare/1.1.0...1.2.0
[1.1.0]: https://github.com/aws/aws-advanced-odbc-wrapper/compare/1.0.0...1.1.0
[1.0.0]: https://github.com/aws/aws-advanced-odbc-wrapper/releases/tag/v1.0.0
