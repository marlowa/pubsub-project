# Admin Service {#admin_service}

## Role

The admin service is a Java web application that manages the credential and access-control
database. It is the only component (besides `db/export_credentials.py`) that touches
PostgreSQL directly. It provides:

- Full CRUD for firms, comp_ids, and gateway permissions.
- Password management: derives SCRAM-SHA-256 credentials, writes them to the database, and
  pushes each change live to **both** authentication service instances via PDU 510/512/514 over
  TLS (`AuthServiceClient`), so that neither instance's in-memory copy goes stale.
- A read-only credential export path (`db/export_credentials.py`) that snapshots current
  credentials to `credentials.toml` for the authentication service to load at startup.

**Technology stack:** Java 17, Javalin 6, Freemarker 2.3, plain JDBC (HikariCP),
PostgreSQL, Maven. No Spring, and no CSS framework.

## Web UI

The UI is server-rendered HTML via Freemarker templates. Styling is a single hand-written
stylesheet, `src/main/resources/static/desktop.css`, bundled in the JAR and served at
`/static/desktop.css` — no CDN dependency, so it works in air-gapped environments. The look
matches the fix-test-client: monospace, grey chrome, dense tables, bevelled buttons.

No CSS framework is used: one sized for touch screens is wrong for a dense desktop
administration tool. The templates are written without classes, so `desktop.css` styles bare
`<main>`, `<article>`, `<hgroup>` and `<mark>`, the `header > nav > ul` menu bar,
`a[role=button]`, `.grid`, and forms written as `<label>Caption <input></label>`.

Branding: the stylesheet declares its recolourable values as custom properties in a `:root`
block, and `brand.css-file` is inlined *after* the stylesheet link, so a site override wins.
See the README for the list.

**Pages:**
- **Firms** — list, create, edit (name, enabled flag). Disabling a firm revokes all its
  comp_id credentials via PDU 512.
- **Comp IDs** — list per firm, create, edit (enabled, locked, force-password-change). Edit
  form shows a warning when re-enabling/unlocking requires a manual password reset. The limits on
  new orders, amends and cancels per second for each session ([gateway_throttles.md](gateway_throttles.md))
  can be given when a comp ID is created and changed when it is edited. Each must be a whole number
  from 0 to 100,000, where 0 means no limit, and a blank field is taken as 0. A value outside that
  range is refused with a message naming the field. A change reaches the gateways at the comp ID's
  first logon after the credentials are next exported, in practice the next trading day: no admin
  message carries it to a running authentication service.
  The New CompID form also has a tick box for each kind of gateway the comp ID may log on to:
  the order gateways (FIX and binary), ticked already, and the drop copy service. At least one must
  be ticked. A trading comp ID needs only the order gateways; a drop copy session's comp ID needs
  only the drop copy service, so that it cannot place orders. The ticked kinds are stored in the
  `comp_id_gateway_permission` table and sent to both authentication service instances with the
  credential, so the new comp ID can log on at once, at any instance of a ticked gateway.
- **Gateway Permissions** — the kinds of gateway a comp ID may log on to, with a form to add one of
  the kinds it does not have yet and a button to remove one. The database refuses any kind but
  `order` and `drop_copy`. A change reaches the gateways when the credentials are next exported and
  the authentication service next starts, in practice the next trading day.
- **Set Password** — per-comp-id page; derives SCRAM → writes DB → sends PDU 510, carrying the
  password, to both authentication service instances, each of which derives its own credential
  from it with a salt of its own.

**Admin UI authentication:** Jenkins-style login system backed by `admin_users.toml` (no
database dependency). BCrypt-hashed passwords (jbcrypt 0.4, cost 12). Two roles:

| Role | Access |
|------|--------|
| `ADMIN` | Full CRUD; all POST routes |
| `VIEWER` | Read-only; POST routes blocked with 403 by `AuthFilter` |

First-run setup wizard (`/setup`) creates the initial ADMIN account when no users exist.
Force-password-change flag is set on admin-created accounts; users are redirected to
`/change-password` on next login. Session auth uses Jetty `SessionHandler`; `AuthFilter`
runs as a Javalin `before()` handler.

**Branding:** three properties in `application.properties`:

| Property | Purpose |
|----------|---------|
| `brand.name` | Product name shown in page titles and nav |
| `brand.logo-url` | Logo image in nav and login page |
| `brand.css-file` | Path to a CSS file inlined into every page for colour overrides |

## CompID Notifications

Credential lifecycle is kept in sync between the database and the live authentication
service via PDU:

| PDU | ID | Trigger |
|-----|----|---------|
| `SetCredentialRequest` | 510 | Comp id created, or password set — carries the plaintext password, protected by TLS, from which the auth service derives the SCRAM credential, and the comp id's session settings read from the database: cancel-on-disconnect, the three throttle limits and the gateway types |
| `SetCredentialResult` | 511 | Auth service confirms credential installed |
| `RemoveCredentialRequest` | 512 | Firm or comp_id disabled, locked, or deleted |
| `RemoveCredentialResult` | 513 | Auth service confirms credential removed |
| `RestoreCredentialRequest` | 514 | Comp_id re-enabled or unlocked; restores pre-derived SCRAM fields |
| `RestoreCredentialResult` | 515 | Auth service confirms credential restored |

**Credential lifecycle gap:** PDU 510 requires the plaintext password, which is never
stored after derivation. Re-enabling or unlocking a comp_id does NOT automatically restore
the auth service credential. The admin must reset the password afterwards. The Edit forms
show a warning when this applies.

PDU 514 (`RestoreCredentialRequest`) carries pre-derived binary SCRAM fields (`StoredKey`,
`ServerKey`, `salt`, `iterations`) and does not require the plaintext password. It is used
by the comp_id and firm re-enable flows to restore credentials previously revoked by
PDU 512.

## Build

```
cd java/admin-service && mvn package
java -jar target/admin-service-*.jar
```

The service listens on `server.port` from `application.properties`, which `deploy.py` fills in
from `[admin_service] server_port` (8082 in every environment file; 8082 is also the default).

**Maven plugins:** Checkstyle, SpotBugs (with DI false-positive exclude filter), JaCoCo
(80% line coverage threshold), OWASP Dependency Check (run manually with
`mvn dependency-check:check`; not bound to the build lifecycle).

**Logging:** SLF4J API + Logback 1.2.13. `logback.xml` suppresses Javalin/Jetty/HikariCP
noise to WARN. Logback 1.5.x is incompatible with Javalin 6.3.0's SLF4J 1.x dependency;
1.2.13 is the correct version. The service writes its log to the file named by the system property `log.file`, which `devenv.py`
sets to `installed/log/admin_service.<trading day>.log`, and to `log/admin_service.log` under its working directory if the property is not
set. It writes nothing to its console, not even the reason it could not start.

## The end of the trading day

The service is started with `--trading-day YYYYMMDD`, as every component is (`devenv.py` gives it to a JAR component
whose environment entry says `takes_trading_day = true`). It subscribes to the `technical_events` topic on both matching
engine publishers, with `TechnicalEventsSubscriber`: one thread for each publisher connects to it and asks for the topic.
The publisher that leads answers with pages, which are acknowledged; the other replies `TopicNotLeader`, keeps the
request, and answers it as soon as it becomes the leader, so the thread waits on it. A thread whose connection ends
connects again and asks from the last record applied. When the end-of-day end of its own trading day arrives, it records it in its last-state file
and exits with status 3, as the C++ components do. Started again after the end of its day, it finds the end in that
file and exits at once with status 3. The design is [start_and_end_of_day.md](start_and_end_of_day.md), section 4.4,
decision 11.

## Configuration

| File | Purpose |
|------|---------|
| `application.properties` | DB URL, JDBC credentials, auth service endpoints, branding, the publishers' `technical_events` listeners (`technical-events.*`) and the last-state file (`end-of-day.last-state-file`) |
| `admin_users.toml` | Admin UI user accounts (BCrypt passwords, roles) — gitignored |

See `java/admin-service/README.md` for full deployment and branding instructions.

## See Also

- [Secure Communications](../operations/secure_comms.md) — SCRAM-SHA-256 derivation, auth service PDU protocol
