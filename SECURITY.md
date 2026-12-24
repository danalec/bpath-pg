# Security Policy

## Supported Versions

| Version | Supported |
| ------- | --------- |
| `0.2.x` | Yes       |

## Reporting a Vulnerability

Please report security vulnerabilities privately via [GitHub Private Vulnerability Reporting](https://github.com/danalec/bpath-pg/security/advisories/new).

Do **not** open public issues for suspected memory safety bugs, SQL injection vectors, denial-of-service crashes in PostgreSQL backend processes, or privilege escalation issues.

## Security Architecture Notes

- `edges_sql` is executed through PostgreSQL's `SPI_prepare` / `SPI_cursor_open` using the caller's active database role and permissions (`SECURITY INVOKER`). Callers must never interpolate untrusted user input directly into `edges_sql`.
- All long-running loops invoke `CHECK_FOR_INTERRUPTS()` so `statement_timeout` and `pg_cancel_backend()` cancel queries safely without leaking heap memory (`PG_TRY` / `PG_FINALLY` cleanup guards).
- All edge weights are validated to be finite before CSR construction; `NaN` and `Infinity` are rejected cleanly with `ERRCODE_DATA_EXCEPTION`.
