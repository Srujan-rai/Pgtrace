# PgTrace Roadmap

Goal: from a solid observability extension (v0.5) to the Postgres extension that tells you **which queries don't belong** — useful for adoption, a conference talk, and credibility. Each release goes through design → plan → build → review, keeps the PG 15–18 CI matrix green, aims for under 5% pgbench overhead (currently 3–8% measured, see below), and never stores literal values from SQL.

## v0.4 — Solid foundation (done)

Correct metrics, readable query text (pg_stat_statements-compatible queryid), tests/CI on PG 15–18, access control, Docker quickstart, honest README.

## v0.5 — Survive restarts (done)

- Persist the query table to disk on shutdown and periodically; reload on startup (pg_stat_statements-style dump file).
- Evict least-used entries when full instead of dropping new queries.
- **Done when:** restart Postgres → stats and "known queries" are still there.

## v0.5.x — Cheaper per-query path

- Measured overhead is 3–8% (8.4% on a fast host), above the 5% target. Cut the per-query cost: avoid the exclusive stats-table lock on every query (e.g. per-entry spinlocks with a shared table lock, as pg_stat_statements does), skip work when nothing changed.
- **Done when:** `bench/overhead.sh` median overhead under 5% on the fast host.

## v0.6 — Learn what's normal (core differentiator)

- `pgtrace.mode = learn | enforce`: in learn mode every query seen becomes "known"; in enforce mode a never-seen query is flagged.
- Per-query baselines (median/spread of latency, rows per call) replace the single global average.
- Per-role baselines: which queries each role normally runs; an app role running an admin-style query is flagged.
- Editable allowlist: `pgtrace_approve(queryid)`, view `pgtrace_known_queries`.
- **Done when:** replay normal pgbench traffic, inject an injection-style query → only that query is flagged.

## v0.7 — Alerting

- Structured JSON line in the server log per alert (Loki/ELK/Datadog pick it up for free).
- Optional `NOTIFY pgtrace_alerts`.
- Rate limiting so a noisy query can't flood logs.
- View `pgtrace_alerts` (what, which role, when, why).
- **Done when:** live demo — attacker probe appears as an alert within a second.

## v0.8 — Observability exports

- Ready-made `postgres_exporter` config + Grafana dashboard.
- Accept W3C `traceparent` alongside `pgtrace.request_id` so app traces link to database queries.

## v1.0 — Proven in real use

- PGXN release; Debian/RPM packages.
- Running on 2–3 real databases; fix what breaks.
- Published overhead benchmarks; "how detection works" doc.

## Deliberately not building

- Web UI (Grafana covers it).
- Blocking queries (firewall mode) — detection is safe, blocking can take down production.
- Machine-learning models — per-query statistics are enough and explainable on stage.
