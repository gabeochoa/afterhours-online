# Wire evolution

The library carries opaque bytes; games own messages. Two builds with the
same game label must play a whole match together. If not, the label is wrong.

| Version | Where | Changes when |
|---|---|---|
| Transport (`kProtocolVersion`) | `core.h` | The library contract breaks. Games never bump it. |
| Game label (`protocol_hash("slime-v3")`) | Hello | Any incompatible message change. This is the gate. |
| Content/save | The game | Content changes; also a label change if wire ids change meaning. |

The label hash is a compatibility guard, not security or a build number.

## Exact exhaustion

`decode_typed` must consume the packet exactly, so adding, removing,
reordering, or retyping a field is a label change — including a trailing
field, and including changing meaning, units, space, or range at the same
type. Growth space (a length, count, flags word with defined unknown bits,
or early-stopping nested blob) only works if designed in before the label
ships, with its rule beside the message and an old-decoder test.

## Format rules

- Type bytes are forever: never reuse or renumber; retired types stay.
  A new type is a label change unless the peer asked for it. Unknown types
  are refused, not skipped.
- Enum and `serialize` field order are format; never sort or insert.
- Bools are 0 or 1. The game checks enum bounds, indices, string limits,
  and finite floats. `WireIn` bounds one container to 1 MiB before
  allocating, and `decode_typed` reads anything worse as malformed.
- Little-endian always, via `zpp_serialize.h` or `serialize.h`. Container
  and length encodings are contracts: a vendored zpp upgrade must pass the
  golden bytes unchanged or change the label.
- Values that must agree exactly across machines are integers in stated
  units, not floats.

Every message gets a golden-byte test: exact bytes, decode, and refusal of
truncated, trailing, and out-of-range variants. On failure, decide the
label first; never just update the bytes.

## Mismatches

Refuse at Hello, before a slot, with distinct Bye reasons:

| Situation | Reason |
|---|---|
| Label differs | `version mismatch: this game is slime-v3` (name yours) |
| Transport differs | `online library mismatch` |
| Full | `server full` |
| Malformed Hello | `malformed hello`, no detail |
| Game rule | The rule, in the game's words |

Mid-match malformed packets are counted and dropped, and the peer dropped
past a small threshold. Never resync by guessing.

## Changing a protocol

1. Change messages and label together; update golden bytes deliberately.
2. Keep an old-Hello test: version Bye, not a crash or slot.
3. State which builds can no longer play together.
