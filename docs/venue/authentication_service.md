# Authentication Service {#authentication_service}

## Role

The authentication service (`applications/authentication_service/`) validates member logons on
behalf of both order gateways, FIX and binary. When a member logs on, the gateway does not check
the password itself — it runs a SCRAM exchange against the authentication service and admits the
session only on a `Granted` result.

It is a small C++ reactor application with one application thread. It holds one piece of state: an
in-memory map of `comp_id → SCRAM credential`, loaded at startup and mutated at runtime by the
admin service (see the **Credential Management** section below).

It runs as an **active/active pair** for HA — instances `a` and `b`, both serving the gateway
at once. It is *not* an arbiter-elected leader/follower pair; see the **HA and Failover**
section below.

## PDU Protocol

Defined in `applications/authentication.dsl`, namespace `pubsub_itc_fw_app`. Two families:

**FIX-logon authentication (gateway ↔ auth, network port):**

| ID | Message | Key fields |
|----|---------|-----------|
| 500 | `AuthenticationRequest` | `request_id` (i64), `comp_id` (string), `client_nonce` (bytes) |
| 501 | `AuthenticationChallenge` | `request_id`, `server_nonce`, `salt`, `iterations` (i32) |
| 502 | `AuthenticationProof` | `request_id`, `client_proof` (32 bytes) |
| 503 | `AuthenticationResult` | `request_id`, `outcome` (enum), `server_signature` (32 bytes), `force_password_change` (bool); on a grant, the comp id's provisioning: cancel-on-disconnect, the three throttle limits `max_place_per_second`, `max_amend_per_second`, `max_cancel_per_second`, and `gateway_types`, the kinds of gateway it may log on to |
| 504 | `AuthenticationHeartbeat` | `heartbeat_number` (i64); sent by the gateway on each connection at its heartbeat interval |
| 505 | `AuthenticationHeartbeatAnswer` | `heartbeat_number`, echoed; sent by the service in reply to each heartbeat |

`request_id` carries the gateway's `ConnectionID` for the FIX session unchanged through all
four messages, so the gateway correlates the result with the correct pending session.

Messages 504 and 505 keep the connection open and let the gateway see that the service is answering;
see **Keeping the connection open** below.

**Credential management (admin service ↔ auth, TLS admin port):**

| ID | Message | Purpose |
|----|---------|---------|
| 510 / 511 | `SetCredentialRequest` / `Result` | Add or replace a compID's credential (from a plaintext password), with the comp id's session settings, which replace what the service held for it: cancel-on-disconnect, the three throttle limits and `gateway_types` |
| 512 / 513 | `RemoveCredentialRequest` / `Result` | Remove a compID's credential |
| 514 / 515 | `RestoreCredentialRequest` / `Result` | Install a pre-derived SCRAM credential (stored/server keys, salt, iterations) |

## SCRAM Authentication Flow

```
FIX client sends Logon
    │
    ▼
Order Gateway  ──AuthenticationRequest(request_id=conn_id, comp_id, client_nonce)──▶  Auth Service
                                                                                        │ look up comp_id
    ◀──────────────AuthenticationChallenge(server_nonce, salt, iterations)──────────────┘
    │ derive client_proof
    ├──────────────AuthenticationProof(client_proof)───────────────────────────────────▶ verify
    ◀──────────────AuthenticationResult(outcome, server_signature)──────────────────────┘
    │
    ▼
Gateway admits (Granted) or rejects (else) the FIX session; verifies server_signature
```

Each exchange is self-contained: SCRAM's nonces are per-exchange and ephemeral, and the
service never persists anything about an in-flight logon. The only durable input is the
credential map.

## Which classes do the work

`ScramExchanges` decides what to answer to each `AuthenticationRequest` and `AuthenticationProof`,
and holds the exchanges between a challenge and its proof, keyed by the gateway's `request_id`.
`AuthenticationThread` decodes each message, asks `ScramExchanges`, and sends and logs the answer.
The split lets the decisions be tested without a reactor: `authentication_service_tests` runs a
real exchange against `ScramExchanges`, deriving each proof from a password as a gateway does, and
checks the configuration loader.

An unknown comp id is answered with `UnknownUser` at once, with no challenge. A wrong password is
answered with `BadPassword`. Both are logged at Info, because each is something a member did and the
service handled.

## Keeping the connection open {#authentication_heartbeat}

Each order gateway holds one connection to each authentication service instance for as long as it
runs. Between logons it has nothing to send on it, and the service closes any connection that has
sent it nothing for `[network] connection_inactivity_limit` (600 seconds in every environment). So
each gateway sends an `AuthenticationHeartbeat` on each connection every
`[timeouts] authentication_heartbeat_interval` (30 seconds), and the service answers each one with an
`AuthenticationHeartbeatAnswer`. A connection carrying heartbeats is never silent for long enough to
be closed. The service's limit still matters: it closes the connection of a gateway that has gone
without closing its socket.

The answers let the gateway tell whether the service is still answering. A service whose process
hangs, or whose machine disappears without closing its sockets, leaves the connection open, so the
gateway would otherwise go on sending logons to it, and each would wait out the 10-second
`scram_auth_timeout` before being refused. Instead the gateway treats anything arriving on the
connection, an answer or part of an exchange, as proof that the service is answering. If nothing has
arrived for three heartbeat intervals, it closes the connection, logs a Warning, and asks the reactor
to connect again (`ApplicationThread::close_and_reconnect`). Logons go to the other instance
meanwhile. Three intervals rather than one, so that a service slow to answer during a burst of logons
does not have a working connection closed.

A new connection is not given logons until something has arrived on it. The gateway sends a
heartbeat as soon as the connection is made, so this takes one round trip. The wait matters because
the operating system completes a connection to a process that is stopped but still holds its
listening socket: a connection being made says nothing about whether the service will answer.

`fix_common::AuthenticationServiceLink` holds this for one connection, and both gateways use it.

Heartbeats and their answers are logged at Debug. A connection becoming usable is logged at Info, a
connection closed because the service stopped answering at Warning, and a connection lost for any
other reason at Warning.

## Credential Management

The authentication service is **not** the writer of the credential state — the admin service
is. The admin service updates the database (the durable source of truth) and pushes the change
to the auth service over the TLS **admin port** as a `SetCredential` / `RemoveCredential` /
`RestoreCredential` PDU, which mutates the in-memory map.

Because HA is active/active, the admin service fans each change out to **both** auth instances
so neither drifts stale (see [admin service](admin_service.md) and
[WAL and HA → Authentication Service HA](../availability/wal_and_ha.md#ha_auth_service)).
On startup, each instance loads the full credential set from `credentials.toml` (a database
export produced by `db/export_credentials.py`), so a restarted instance is current as of that
export.

The export also carries each comp id's provisioning: cancel-on-disconnect, throttle limits and
gateway types. The service loads them with the credential, sends them on `AuthenticationResult`
when a logon is granted, and writes them back out whenever it rewrites `credentials.toml` after a
credential change; a field it did not write back would be lost at the next restart.

Every credential must give `cancel_on_disconnect_enabled`, the three throttle limits and
`gateway_types`; one that leaves any of them out stops the service from starting, naming the
credential, and so does a throttle limit outside 0 to 100,000. Only
`cancel_on_disconnect_grace_period` may be left out, and is when the comp id has no grace period of
its own, which is how a comp id starts: the gateway's own `[cancel_on_disconnect] grace_period` then
applies, and goes on applying when an operator changes it.

**Settings sent with a password.** A `SetCredentialRequest` carries the comp id's session settings as
the database holds them: whether its orders are cancelled when a session is lost, its grace period
when it has one of its own, its three throttle limits and its gateway types. The service replaces
what it held for the comp id with these and writes them to `credentials.toml`, so a comp id created
in the administration service logs on at once with the settings it was given. The administration
service reads them back from the database after creating the comp id, and sends them with every
password change.

**Gateway types.** `gateway_types` lists the kinds of gateway the comp id may log on to, from the
database's `comp_id_gateway_permission` table: `order` for the FIX and binary order gateways, and
`drop_copy` for the drop copy service. The service passes the names on without interpreting them.
Each gateway refuses a logon whose list does not hold its own kind, whichever instance of the gateway
it is, after checking the service's signature, so the list can be trusted. A credential with no list
has none, and its comp id may log on nowhere. A `SetCredentialRequest` replaces the comp id's list
with the one it carries.

## HA and Failover

Active/active, caller-selected — see
[WAL and HA → Authentication Service HA](../availability/wal_and_ha.md#ha_auth_service)
for the full model. In short:

- Both instances (`a`, `b`) run and serve simultaneously; neither is elected, neither is
  promoted, and there is no arbiter, WAL, or epoch/fencing involved.
- The gateway connects to both and has a try-first/backup preference (a *caller* preference,
  not an election). It sends a logon to instance `a` when `a` is answering, and to `b` when `a`
  is not. If no instance is connected and answering, the logon is refused: the FIX gateway sends
  a Logout with the text "Authentication service unavailable", and the binary gateway refuses it
  with `AuthenticationUnavailable`. An already-established session is unaffected (it does not
  re-authenticate); only new logons exercise the failover.
- An instance counts as not answering when its connection is lost, and also when nothing has
  arrived on the connection for three heartbeat intervals; see **Keeping the connection open**.
- Verified by `ha_test.py` scenario 17 (kill instance `a`; a fresh FIX logon is authenticated
  by instance `b`) and scenario 110 (stop instance `a` with SIGSTOP and leave it stopped; the
  gateway closes its connection to `a`, and a fresh logon is authenticated by `b`). Scenario 110
  also checks that neither connection is lost while both instances answer, with the gateway's
  heartbeat at 1 second and the services' inactivity limit at 4.

## Port Allocation

Two listeners per instance, with the same ports in every environment file:

| Listener | Instance `a` | Instance `b` | Peer |
|----------|:------------:|:------------:|------|
| `[network]` — logon authentication (plain TCP) | 11070 | 11071 | Order gateways |
| `[admin]` — credential management (TLS) | 11072 | 11073 | Admin service |

The admin channel is TLS, and each end checks the other, because whoever connects to it can set any
member's password. The service presents a certificate signed by the operator's certificate authority
(`admin_a.crt` or `admin_b.crt`, made by `deploy.py`, naming the host the administration service reaches
it at) and accepts only a client presenting a certificate that authority signed. The administration
service presents the operator's certificate, and accepts only a service whose certificate the authority
signed and names the host it connected to. The network channel carries the SCRAM exchange only, and is
not encrypted.

## Configuration

`authentication_service_a.toml` / `authentication_service_b.toml`:

| Section / key | Purpose |
|---------------|---------|
| `credentials_file` | Path to the credential export loaded at startup (`credentials.toml`) |
| `[network] listen_host / listen_port` | Gateway-facing SCRAM listener |
| `[network] connection_inactivity_limit` | How long a gateway's connection may send nothing before the service closes it; 600 seconds. Must be well above the gateways' `authentication_heartbeat_interval` |
| `[admin] listen_port` | Admin-service credential-management listener |
| `[admin] tls_certificate_path / tls_private_key_path / tls_ca_path` | Admin-channel TLS. `tls_ca_path` is required and names the operator's certificate authority: a client is accepted only with a certificate it signed. A configuration with no authority, or with `tls_require_client_certificate`, is refused |
| `[technical_events] primary_host / primary_port / secondary_host / secondary_port` | Where each matching engine publisher serves the `technical_events` topic. The authentication service subscribes to it to learn of the end of the trading day, and stops for the end of day when the end-of-day end of its own day arrives ([start_and_end_of_day.md](start_and_end_of_day.md), section 4.4, decision 10c). `deploy.py` fills these in; a publisher the environment does not start has an empty host and is not connected to |
| `[end_of_day] last_state_file` | The file of this instance's last trading state, which outlives the day. It records the end of the day once seen, and is read first at start-up: an authentication service that finds the end of its own day there exits at once, with status 3 |
| `[logging]`, `[metrics]`, `[reactor]`, `[event_queue_pool]`, `[command_queue_pool]` | Standard framework sections |

Config placeholders use the `auth_service_a_*` / `auth_service_b_*` namespace, expanded from
the `[auth_service_a]` / `[auth_service_b]` sections of the environment TOML by `deploy.py`.

## See Also

- [Secure Comms](../operations/secure_comms.md) — SCRAM design, TLS, and the auth PDU protocol
- [WAL and High Availability](../availability/wal_and_ha.md#ha_auth_service) — the active/active HA model
- [Admin Service](admin_service.md) — the single writer of credential state
- [Order Gateway](fix_order_gateway.md) — the caller that runs the SCRAM exchange per logon
