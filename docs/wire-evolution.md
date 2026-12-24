# Wire evolution: what may change, and what a mismatch says

The library carries opaque bytes. Games own their messages. This is the
policy that keeps two builds of a game from misunderstanding each other
silently, which is the only failure mode worse than refusing to connect.

## Three versions, three jobs

| Thing | Lives where | Changes when |
|---|---|---|
| Transport protocol (`kProtocolVersion`) | `core.h` | The library's own event or channel contract changes incompatibly. A game never bumps it. |
| Game protocol label (`protocol_hash("slime-v3")`) | The game's Hello | Any message changes incompatibly, by the rules below. This is the compatibility gate. |
| Content or save version | The game, wherever it already is | Content changes. It is not a wire gate unless the wire carries content ids whose meaning moved, in which case it is also a label change. |

The label hash is a compatibility guard, not security, identity, or a
build number. Two builds with the same label must be able to play a whole
match. If that sentence is not true, the label is wrong, however small
the change felt.

## The v1 rule: exact exhaustion

`decode_typed` requires the archive to consume the packet exactly.
Trailing bytes are a different, incompatible packet, not a newer peer
being generous.

That makes the honest answer to "can I add a field at the end?" **no,
not under the same label.** An older build will refuse the packet, which
is correct behaviour and a broken match. Adding, removing, reordering,
or retyping a field is a label change. So is changing a field's meaning,
units, coordinate space, or range while keeping its type — the bytes
still parse, which makes it worse, not safer.

There is exactly one way to have optional trailing data: design it in
before the label ships. A message that carries a length, a count, a
flags word with defined unknown-bit behaviour, or a nested blob whose
decoder is allowed to stop early can grow inside that space. Write the
growth rule beside the message when you do it, and test an old decoder
against new bytes. Retrofitting tolerance is a label change like
everything else.

## Message types

- The type byte is forever. Never reuse a retired value, never renumber
  to close a gap. A retired type stays in the enum with a comment.
- A new message type under the same label is only safe if no peer can
  receive it from a build that knows it unless the other side asked —
  in practice, that means it is a label change too. Unknown types are
  refused, not skipped: skipping is how a match desyncs politely.
- Enum order inside a message is wire format. Append with a label
  change; never sort, never insert.
- Bools are one byte, 0 or 1. Anything else is malformed, not truthy.
  `decode_typed` proves shape; the game proves meaning, including enum
  bounds, indices, string limits, and finite floats.
- Strings and containers carry limits the decoder enforces before
  allocating. A length prefix is an invitation, not an instruction.

## Encoding is part of the protocol

- Little-endian, always, through `zpp_serialize.h` or `serialize.h`.
  A default-endian zpp archive at a call site is a bug even when both
  test machines are little-endian.
- Field order in a `serialize` function is the format. Reordering a
  struct for tidiness must not reorder its archive.
- Container encodings, string length widths, and archive options are
  contracts. Upgrading vendored zpp::bits requires the golden bytes
  below to pass unchanged, or a label change with its eyes open.
- Floats are bits, not decimals. A value that must agree exactly across
  machines should be an integer in stated units.

## Golden bytes

Every message type gets a golden-byte test: a known value, its exact
bytes written out, decode of those bytes, and refusal of truncated,
trailing, and out-of-range variants. This is the test that turns "I only
renamed a field" from a claim into a check. When a golden test fails,
the fix is never to update the bytes in the same breath: first decide
whether the label changes, then update both together.

## What a mismatch says

Refusal happens at Hello, before a slot is taken, and the Bye reason
names the actual problem in words a person can act on. Distinct reasons,
at minimum:

| Situation | Bye reason shape |
|---|---|
| Label hash differs | `version mismatch: this game is slime-v3` — name yours; the other build may be too old to name its own |
| Transport protocol differs | `online library mismatch` |
| Server full | `server full` (the handshake helper spells this one) |
| Malformed or hostile Hello | `malformed hello`, no detail worth leaking |
| Game rule (name, match started, password) | The rule, in the game's words |

Do not collapse these into "connection failed", and do not accept the
connection and let packets fail one at a time. A client that can display
the reason should; a client too old to decode the Bye still gets a
closed connection at Hello time, which is the best an old build can be
given.

Mid-match, a malformed packet from a welcomed peer is a bug or an
attack, not a version negotiation. Count it, drop the packet, and drop
the peer past a small threshold the game chooses. Never resync by
guessing.

## Changing a protocol, in order

1. Change the messages and the label together.
2. Update golden bytes deliberately, message by message.
3. Keep the old label's Hello refusal test: an old Hello must get the
   version Bye, not a crash or a slot.
4. Say in the change description which builds can no longer play
   together. For a shipped game that sentence is the release note.
