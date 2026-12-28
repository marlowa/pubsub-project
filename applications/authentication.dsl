# -----------------------------------------------------------------------------
#  authentication.dsl
#
#  PDU protocol between the gateway and the authentication service.
#
#  The authentication service is a standalone process. The gateway connects
#  to it as a TLS client. The connection carries PDU-framed messages defined
#  here. No FIX protocol concepts appear anywhere in this file — the
#  authentication service is protocol-agnostic; it is the gateway's
#  responsibility to extract credentials from whichever client protocol it
#  speaks and map them onto this protocol.
#
#  Authentication mechanism: SCRAM-SHA-256 (RFC 5802)
#
#  SCRAM avoids transmitting the plaintext password over the wire. The
#  gateway and authentication service exchange a four-message challenge-
#  response sequence. Only a derived proof travels on the wire; the
#  authentication service stores only a salted hash and never sees the
#  plaintext password.
#
#  The binary fields (client_nonce, server_nonce, salt, client_proof,
#  server_signature) are carried as DSL bytes fields: length-prefixed raw
#  byte sequences. No base64 encoding is needed; the connection is
#  TLS-protected and bytes carries arbitrary binary content directly.
#
#  Exchange sequence:
#
#    Gateway                           Authentication Service
#       |                                        |
#       |--- AuthenticationRequest ------------->|  comp_id + client nonce
#       |<-- AuthenticationChallenge ------------|  server nonce, salt, iterations
#       |    (gateway computes client proof)     |
#       |--- AuthenticationProof -------------->|  client proof
#       |<-- AuthenticationResult --------------|  outcome + server signature
#       |    (gateway verifies server signature) |
#
#  Request correlation:
#    Each gateway may have multiple logons in flight simultaneously (one per
#    incoming FIX session). The gateway assigns a request_id to each
#    AuthenticationRequest and the authentication service echoes it in all
#    subsequent messages for that exchange. The request_id is opaque to the
#    authentication service; it is the gateway's correlation handle.
#
#  ID range:
#    500-599 reserved for the authentication service protocol.
#    100-401 are used by the messages between components (venue_messages.dsl, lease_messages.dsl).
#    1000+   are used by the equity order topics.
#
#  Admin channel:
#    510-519 are used by the TLS admin channel (SetCredential, RemoveCredential etc.).
#    The admin channel uses TlsRawBytes transport with the same 24-byte PDU
#    header framing as FrameworkPdu connections.
#
# -----------------------------------------------------------------------------

# ---------------------------------------------------------------------------
# Wire-level framing constants for the admin channel.
# These are emitted by the Java generator as outer-class constants and used
# by PduChannel to frame all admin PDUs. They must match the C++ framework
# constants in AuthenticationThread.cpp (admin_pdu_header_size, etc.).
# ---------------------------------------------------------------------------

framing {
    pdu_header_size = 24
    pdu_canary      = 0xC0FFEE00
    pdu_version     = 1
}

# ---------------------------------------------------------------------------
# AuthenticationOutcome
# ---------------------------------------------------------------------------

enum AuthenticationOutcome : i32 {
    Granted             = 0
    BadPassword         = 1
    AccountLocked       = 2
    AccountDisabled     = 3
    PasswordExpired     = 4
    ForcePasswordChange = 5
    ServiceUnavailable  = 6
    UnknownUser         = 7
}

# ---------------------------------------------------------------------------
# AuthenticationRequest (id=500)
#
# Sent by the gateway to initiate authentication for one logon attempt.
# The client_nonce is a cryptographically random byte sequence generated
# by the gateway for this specific exchange; it must not be reused.
# ---------------------------------------------------------------------------

message AuthenticationRequest (id=500, version=1)
    i64    request_id      # gateway-assigned correlation handle, echoed in all replies
    string comp_id         # the identity being authenticated
    bytes  client_nonce    # random bytes, generated fresh per attempt by the gateway
end

# ---------------------------------------------------------------------------
# AuthenticationChallenge (id=501)
#
# Sent by the authentication service in response to AuthenticationRequest.
# The server_nonce is the client_nonce with a server-generated suffix
# appended, as specified by RFC 5802.
# salt and iterations are the parameters stored for this comp_id and are
# needed by the gateway to derive the client proof via PBKDF2.
# ---------------------------------------------------------------------------

message AuthenticationChallenge (id=501, version=1)
    i64    request_id      # echoed from AuthenticationRequest
    bytes  server_nonce    # client_nonce with server-generated suffix appended
    bytes  salt            # the stored salt for this comp_id
    i32    iterations      # PBKDF2 iteration count stored for this comp_id
end

# ---------------------------------------------------------------------------
# AuthenticationProof (id=502)
#
# Sent by the gateway after it has derived the SCRAM client proof using
# the password, salt, iterations, and both nonces from the challenge.
# The plaintext password never leaves the gateway.
# ---------------------------------------------------------------------------

message AuthenticationProof (id=502, version=1)
    i64    request_id      # echoed from AuthenticationRequest
    bytes  client_proof    # SCRAM-SHA-256 ClientProof as defined by RFC 5802
end

# ---------------------------------------------------------------------------
# AuthenticationResult (id=503)
#
# The final message in the exchange, sent by the authentication service.
# server_signature is the SCRAM ServerSignature as defined by RFC 5802.
# The gateway must verify it to confirm it is speaking to the genuine
# authentication service and not an impostor (mutual authentication).
# server_signature is only meaningful when outcome is Granted or
# ForcePasswordChange; it is empty for all other outcomes.
# ---------------------------------------------------------------------------

message AuthenticationResult (id=503, version=1)
    i64                   request_id              # echoed from AuthenticationRequest
    AuthenticationOutcome outcome
    bytes                 server_signature        # SCRAM ServerSignature; empty on failure
    bool                  force_password_change   # true when outcome is Granted but the credential must be renewed
    # Cancel-on-disconnect for this comp id: what the gateway does with the session's
    # resting orders when the connection goes away.  Provisioned in the database beside
    # the credential and delivered here so it arrives WITH the session rather than
    # needing a second lookup on a path where the gateway has no database access.
    #
    # Both are optional, and absent means this member expressed no preference -- the
    # gateway applies its own [cancel_on_disconnect] default.  That is deliberately not
    # the same as false or zero: an operator raising the venue-wide window must not have
    # to revisit every member, so "said nothing" has to stay distinguishable from
    # "asked for the value that happens to be the default today", all the way from the
    # database column to the gateway.
    #
    # Trailing and optional, which is this project's compatible-extension pattern: an
    # older gateway ignores them and keeps using its configured defaults.
    optional bool         cancel_on_disconnect_enabled
    optional i32          cancel_on_disconnect_grace_period_seconds
    # Gateway throttles for this comp id: the most commands of each kind that one session
    # may send in any one second. Each session of the comp id counts its own commands.
    # Zero means no limit, and the largest permitted value is 100000. Not optional: the
    # database column is never empty and the gateway has no default of its own, so the
    # value sent is always the value applied. See docs/venue/gateway_throttles.md.
    i32                   max_place_per_second
    i32                   max_amend_per_second
    i32                   max_cancel_per_second
    # The kinds of gateway this comp id may log on to, from the database's
    # comp_id_gateway_permission table: "order" for the FIX and binary order gateways,
    # "drop_copy" for the drop copy service. Each gateway refuses a logon whose list
    # does not hold its own kind, whichever instance of the gateway it is, so an empty
    # list means the comp id may log on nowhere. This service passes the names on
    # without interpreting them. Sent only with Granted, like the rest of the policy.
    list<string>          gateway_types
end

# ---------------------------------------------------------------------------
# AuthenticationHeartbeat (id=504)
#
# Sent by the gateway on each of its connections to an authentication
# service at a fixed interval, the gateway's
# timeouts.authentication_heartbeat_interval. It does two things.
#
# It keeps the connection open. The service closes any connection on which
# it has received nothing for its network.connection_inactivity_limit, and
# between logons a gateway has nothing else to send.
#
# It lets the gateway find out that the service has stopped answering while
# the connection stays open, as happens when the service's process hangs or
# its machine disappears without closing the socket. The service answers
# every heartbeat with AuthenticationHeartbeatAnswer. A gateway that has
# received nothing on a connection for three heartbeat intervals closes it,
# sends its logons to the other instance, and connects again.
#
# A newly made connection is not used for logons until something has
# arrived on it, because the operating system completes a connection to a
# process that is stopped but still holds its listening socket.
#
# The message carries a number, and the answer echoes it, so that a Debug
# log on either side can pair each heartbeat with its answer. A message
# with no fields could not be sent at all: the framework refuses a PDU
# whose payload is empty and closes the connection it arrived on.
# ---------------------------------------------------------------------------

message AuthenticationHeartbeat (id=504, version=1)
    i64 heartbeat_number   # counts up from 1 in each gateway, across all its connections
end

# ---------------------------------------------------------------------------
# AuthenticationHeartbeatAnswer (id=505)
#
# Sent by the authentication service on the same connection in reply to
# each AuthenticationHeartbeat.
# ---------------------------------------------------------------------------

message AuthenticationHeartbeatAnswer (id=505, version=1)
    i64 heartbeat_number   # echoed from the AuthenticationHeartbeat answered
end

# ---------------------------------------------------------------------------
# SetCredentialOutcome
# ---------------------------------------------------------------------------

enum SetCredentialOutcome : i32 {
    Success       = 0
    InvalidInput  = 1
    InternalError = 2
}

# ---------------------------------------------------------------------------
# SetCredentialRequest (id=510)
#
# Sent by an admin tool to the authentication service over the TLS admin
# channel to create or update the SCRAM-SHA-256 credential for a comp_id.
# The plaintext password is transmitted; TLS protects it in transit. The
# service derives stored_key, server_key, salt, and iterations server-side
# and persists them to the credentials file. The plaintext is not retained.
#
# iterations: 0 = use the server default (4096). Values outside [1000,1000000]
# are rejected as insecure or impractical.
# ---------------------------------------------------------------------------

message SetCredentialRequest (id=510, version=1)
    i64          request_id    # caller-assigned correlation handle
    string       comp_id       # identity to create or update
    string       password      # plaintext password, protected by TLS
    i32          iterations    # PBKDF2 iteration count; 0 = server default (4096)
    # The comp id's session settings, as the database holds them. They replace what
    # the service held for the comp id, so that a comp id created in the administration
    # service can log on at once with the settings it was given, and the service's
    # credentials file always holds them. The administration service sends them with
    # every password change.
    #
    # cancel_on_disconnect_enabled: whether a lost session's resting orders are cancelled.
    # cancel_on_disconnect_grace_period_seconds: how long they wait for a reconnect first;
    #   absent when the comp id has no grace period of its own, and so takes the gateway's.
    # max_*_per_second: the most commands of each kind one session may send in a second,
    #   0 for no limit, at most 100000.
    # gateway_types: the kinds of gateway the comp id may log on to
    #   (see AuthenticationResult.gateway_types).
    bool         cancel_on_disconnect_enabled
    optional i32 cancel_on_disconnect_grace_period_seconds
    i32          max_place_per_second
    i32          max_amend_per_second
    i32          max_cancel_per_second
    list<string> gateway_types
end

# ---------------------------------------------------------------------------
# SetCredentialResult (id=511)
#
# Sent by the authentication service in response to SetCredentialRequest.
# ---------------------------------------------------------------------------

message SetCredentialResult (id=511, version=1)
    i64                  request_id
    string               comp_id
    SetCredentialOutcome outcome
end

# ---------------------------------------------------------------------------
# RemoveCredentialOutcome
# ---------------------------------------------------------------------------

enum RemoveCredentialOutcome : i32 {
    Success      = 0
    NotFound     = 1
    InvalidInput = 2
    InternalError = 3
}

# ---------------------------------------------------------------------------
# RemoveCredentialRequest (id=512)
#
# Sent by an admin tool to the authentication service over the TLS admin
# channel to remove the credential for a comp_id from the in-memory store
# and the credentials file. Sent when a comp_id or its owning firm is
# disabled, locked, or deleted so that the auth service immediately stops
# accepting authentication for that identity without requiring a restart.
# ---------------------------------------------------------------------------

message RemoveCredentialRequest (id=512, version=1)
    i64    request_id    # caller-assigned correlation handle
    string comp_id       # identity to remove
end

# ---------------------------------------------------------------------------
# RemoveCredentialResult (id=513)
#
# Sent by the authentication service in response to RemoveCredentialRequest.
# NotFound is not an error; it means the comp_id was already absent.
# ---------------------------------------------------------------------------

message RemoveCredentialResult (id=513, version=1)
    i64                    request_id
    string                 comp_id
    RemoveCredentialOutcome outcome
end

# ---------------------------------------------------------------------------
# RestoreCredentialOutcome
# ---------------------------------------------------------------------------

enum RestoreCredentialOutcome : i32 {
    Success       = 0
    InvalidInput  = 1
    InternalError = 2
}

# ---------------------------------------------------------------------------
# RestoreCredentialRequest (id=514)
#
# Sent by an admin tool to the authentication service over the TLS admin
# channel to restore a previously-derived SCRAM-SHA-256 credential for a
# comp_id without requiring the plaintext password.  Used when re-enabling a
# firm or comp_id, or unlocking a comp_id, where the plaintext password is no
# longer available but the stored SCRAM fields are still in the database.
#
# The four binary fields (stored_key, server_key, salt, iterations) are
# exactly those stored in the pubsub_comp_id DB table.  The authentication
# service installs them directly into its in-memory credential map and
# persists them to credentials.toml — no password derivation is performed.
#
# stored_key must be exactly 32 bytes (SHA-256 output).
# server_key must be exactly 32 bytes (HMAC-SHA-256 output).
# salt must be non-empty (typically 16 bytes).
# iterations must be in [1000, 1000000].
# ---------------------------------------------------------------------------

message RestoreCredentialRequest (id=514, version=1)
    i64    request_id    # caller-assigned correlation handle
    string comp_id       # identity to restore
    bytes  stored_key    # SHA-256(HMAC-SHA-256(SaltedPassword, "Client Key")), 32 bytes
    bytes  server_key    # HMAC-SHA-256(SaltedPassword, "Server Key"), 32 bytes
    bytes  salt          # PBKDF2 salt, binary
    i32    iterations    # PBKDF2 iteration count
end

# ---------------------------------------------------------------------------
# RestoreCredentialResult (id=515)
#
# Sent by the authentication service in response to RestoreCredentialRequest.
# ---------------------------------------------------------------------------

message RestoreCredentialResult (id=515, version=1)
    i64                      request_id
    string                   comp_id
    RestoreCredentialOutcome outcome
end
