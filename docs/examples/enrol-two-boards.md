# A laptop enrols two boards

This page starts from two boards just out of their boxes and ends with a link between them that no
stranger can join. A laptop claims each board, writes each one a signed credential, and leaves. From
then on the boards recognise each other without the laptop, a server or a network account.

It is the third policy of [A secure board-to-board link](secure-board-to-board-link.md), issued
credentials, with the issuing half shown. The program is
[`enrol_two_boards.cpp`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/policies/cwt/examples/enrol_two_boards.cpp).
CI builds it and runs it as the `example_enrol_two_boards` test, with the laptop and both boards in
one process, over Noise links on loopback UDP. It has not been run on two physical boards yet.

```{mermaid}
sequenceDiagram
  accTitle: A laptop claims two boards, issues credentials, and the boards meet
  accDescr: The laptop dials board A and then board B, each under the key on that board's label, and each board pins the laptop's key. The laptop writes each board an issuer list and a credential. Board A then dials board B under the fleet key, each checks the other's credential, and board A writes board B's lamp.
  participant A as board A
  participant L as laptop
  participant B as board B
  L->>A: claim, under A's label key
  L->>B: claim, under B's label key
  Note over A,B: each board pins the laptop's key
  L->>A: write /trust/issuers and /trust/credential
  L->>B: write /trust/issuers and /trust/credential
  Note over L: the laptop may leave
  A->>B: dial under the fleet key, both show credentials
  A->>B: write /lamp
```

## 1. What is trusted at each step

| Step | Each side trusts | It does not protect against |
| --- | --- | --- |
| Factory | the board: whoever put the label key and the fleet key in it | a leaked fleet key: its holder can start handshakes, and still needs a credential |
| Claim | the board: the first key it sees under its label key, for good. The laptop: whoever holds the label key | someone who read the label and dialled first |
| Issue | the board: its pinned owner, and nobody else, to write `/trust` | a stolen laptop: whoever holds the owner's key and the issuer key is the owner |
| Meet | each board: a credential signed by an issuer on its list, for the key the peer just proved | a board that was enrolled and then taken over: it keeps its role until it is revoked |
| Command | the ACL: the role in the credential | a mistake in the ACL |

Two keys never cross a link. The label key is read off the label, and the fleet key is put in at the
factory; the rule is in [reference 23 §2](../reference/23-noise-link-binding.md). So an owner cannot
hand a board from another maker the fleet key over this procedure.

**Trust on first use protects less than it seems.** The board cannot tell the owner from anybody
else who has the label key; it only remembers who came first. If a claim is refused on a new board,
somebody was there before: do a factory reset and claim it again before you put it to work. A
real board must write the pin to flash before it answers, or a reboot opens it to the next first
comer; the example keeps it in memory.

## 2. What each board holds

A board has a node key it generated itself, the two pre-shared keys, and three vertices under
`/trust`:

| Vertex | Holds | Written by |
| --- | --- | --- |
| `/trust/issuers` | the issuers this board accepts, 40 bytes each | the owner |
| `/trust/revoked` | the keys it refuses, 32 bytes each | the owner |
| `/trust/credential` | its own credential, which it shows its peers | the owner |

The first two are the lists of the [CWT verifier](../modules/cwt-verifier.md) module, which has
their format.

A board has two links, and each has its own host, that is its own keys and its own policy. The
claim link knows only the label key, and it is the one place an owner is made:

```{literalinclude} /cpp/policies/cwt/examples/enrol_two_boards.cpp
:language: cpp
:start-at: "/** @brief The policy of a board's claim link"
:end-before: "struct board_t {"
```

The link between boards knows only the fleet key. A peer there needs a credential the module
accepts, and no credential can carry the role `owner`:

```{literalinclude} /cpp/policies/cwt/examples/enrol_two_boards.cpp
:language: cpp
:start-at: "/** @brief The policy of the link between boards"
:end-before: "/** @brief Let @p who read"
```

Keep the two apart. With one host for both links, a peer that knows only the fleet key could be the
first one an unclaimed board sees.

An inheritable ACL entry on `/trust` lets the subject `owner` write there, and `/lamp` has one for
the role `switch`. Everything else is refused.

## 3. Claim

The laptop reads the label (a QR code, for example) and dials the board under that key. The board
has seen nobody yet, so it pins the laptop's key and calls it `owner`. The laptop learns the board's
own public key from the same handshake, which is what it signs next.

A second laptop that also knows the label key gets as far as the handshake and is refused there. The
board does not say why; it counts `noise_identity_refused`.

A LISTEN link over UDP holds one peer at a time, which is another reason for two links.

## 4. Issue

A credential is a CWT (RFC 8392) in a COSE_Sign1: the issuer's name, the board's role, an end date
and the board's public key, signed with the issuer's Ed25519 key. Only the laptop has the code and
the key to make one:

```{literalinclude} /cpp/policies/cwt/examples/enrol_two_boards.cpp
:language: cpp
:start-at: "/** @brief A credential (CWT, RFC 8392"
:end-before: "/** @brief This issuer's record"
```

The laptop then makes two ordinary writes to each board: its own record in `/trust/issuers`, and
the board's credential in `/trust/credential`. Nothing in the credential is secret, and it is of no
use to anyone who lacks the board's private key.

The board shows the new credential from its next handshake on. The node key borrows the credential's
bytes and does not copy them, so replace them only while no handshake runs.

## 5. Meet

Board A dials board B under the fleet key. Each proves its node key, shows its credential, and
checks the other's: the signature, the end date, the key and the revocation list. The role in the
credential becomes the peer's subject, and the ACL gives that subject its rights.

From here a command is a plain write, encrypted like every frame on the link. It carries no
signature and no credential, and no rights are looked up anywhere but in the board's own ACL.

A board needs the date to judge the end date. One that has no clock yet refuses a credential with
an end date, so set its time first; the laptop can write it while it is there.

## 6. Revoke, and replace an issuer

| To | Write | Takes effect |
| --- | --- | --- |
| revoke one board | its key into `/trust/revoked` on every board it may meet | at once: the live session ends, and the next handshake is refused |
| add an issuer | the whole new list into `/trust/issuers` | at the next handshake |
| remove an issuer | the list without it | at the next handshake; a live session goes on |

A write replaces the list, so send all of it. A credential is judged when a session starts and not
again. So removing an issuer leaves live sessions up, and so does a credential's end date: a session
that is running when the date passes goes on until it ends for another reason. Revoke the key to end
it now. A board that was out of reach when you revoked does not know yet, so give credentials
an end date and renew them; it bounds how long such a board can start new sessions.

```{literalinclude} /cpp/policies/cwt/examples/enrol_two_boards.cpp
:language: cpp
:start-at: "std::puts(\"4. revoke board a"
:end-before: "std::printf(\"RESULT"
```

## 7. What a real product adds

- **It keeps things in flash:** the node key, the pin, the lists, the credential, and the boot
  number behind `boot_counter_t`. The example keeps all of them in memory.
- **It opens the claim only on purpose,** for example while a button is held, so that a board on a
  shelf does not take the first comer.
- **It has a factory reset** that clears the pin and `/trust`.
- **It guards the laptop's keys.** Back up the issuer key; if it is lost, every board has to be
  claimed again.

## Source

```{literalinclude} /cpp/policies/cwt/examples/enrol_two_boards.cpp
:language: cpp
:linenos:
```

See also: [A secure board-to-board link](secure-board-to-board-link.md) ·
[CWT verifier](../modules/cwt-verifier.md) · [Noise links](../concepts/security/noise-link.md) ·
[Access control lists](../concepts/security/acl.md) ·
[Subjects and identity](../concepts/security/identity.md).
