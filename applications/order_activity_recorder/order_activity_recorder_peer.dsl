# Copyright (c) 2026 Andrew Marlow
# SPDX-License-Identifier: MIT
# ============================================================
#  Order activity recorder -- messages between its two instances
# ============================================================
#
#  The messages the two instances of the order activity recorder send
#  each other, apart from the lease messages by which they decide which
#  of them leads. The lease messages are the library's, and are the
#  same for every pair of the venue's components
#  (pubsub_itc_fw/leader_follower.dsl). These concern the recorder
#  alone, and travel on the same connection as its lease messages.
#
#  The design is docs/pubsub/oar_external_stream.md, section 12.
#
#  Message id 251 is the recorder's.
# ============================================================

# ------------------------------------------------------------
#  251 -- RecorderConnectionReport
#  Sent by each instance to the other once a second: whether the
#  sender has a connection to the external messaging system now.
#
#  The leading instance uses it to decide whether to give up the lead.
#  It does so only when it has itself had no connection for longer
#  than its Critical alarm time, and the other instance said in the
#  last 3 seconds that it has one. A report older than that counts as
#  saying that the other instance has no connection, so an instance
#  that has died, or that cannot be reached, is never given the lead
#  this way.
# ------------------------------------------------------------
message RecorderConnectionReport (id=251, version=1)
    i64  instance_id # the instance that sends the report: 1 or 2
    bool connected   # whether it has a connection to the external messaging system now
end
