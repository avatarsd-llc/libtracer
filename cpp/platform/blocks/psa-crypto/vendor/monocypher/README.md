# Monocypher 4.0.2, vendored for Edwards arithmetic and Ed25519 on the psa-crypto backend

mbedTLS has no Ed25519 and no Edwards arithmetic, neither 3.6 LTS nor the TF-PSA-Crypto in
ESP-IDF 6.0, so the psa-crypto block takes Ed25519 verify (`crypto_ed25519_check`) from
Monocypher (maintainer decision 2026-12-25, #1995). It lands with #3336 for #1995's verify and
has no caller in #3336 itself: the Noise static key's ed25519-to-X25519 map stays portable on
psa, since Monocypher's map gave no flash saving on an ESP32-C6 image (maintainer decision
2026-12-25, #3336). Only the psa-crypto backend compiles these files; the sodium and
openssl backends use their library's own.

| | |
| --- | --- |
| Upstream | <https://monocypher.org/>, `monocypher-4.0.2.tar.gz` from <https://monocypher.org/download/> |
| Tarball SHA-256 | `38d07179738c0c90677dba3ceb7a7b8496bcfea758ba1a53e803fed30ae0879c` |
| Licence | dual BSD-2-Clause or CC0-1.0, `LICENCE.md` here, unmodified |
| Audit | Cure53, 2017, of Monocypher 2.0.x: <https://monocypher.org/quality-assurance/audit>. 4.0.2 is a later release of the same code base, not the audited version. |

The four files are copied unmodified from the tarball:

| File | From | SHA-256 |
| --- | --- | --- |
| `monocypher.c` | `src/` | `afe2b098c8569577a84488e0b98d276d1fba6506adea68bb9241a52111734c59` |
| `monocypher.h` | `src/` | `f78bb31255cfb7beba66afd2137f5194c8a025cf40488b6cc1e295234d43f374` |
| `monocypher-ed25519.c` | `src/optional/` | `7c9b16056cbd27521919e8a6f56a228808b9e718afc42e3d33f28c08e5abdee2` |
| `monocypher-ed25519.h` | `src/optional/` | `bd546edcd468d64e28caa3dbf4b1d6bfad7435c0ce994723fd81aae26405121b` |

`monocypher-ed25519.c` is Ed25519 with SHA-512 (RFC 8032); Monocypher's own `crypto_eddsa_*`
use BLAKE2b and are not called. The linker keeps only the verify path.

To update: download the new tarball, check its SHA-256 against the release notes, copy the four
files and `LICENCE.md`, update the table above, and run the RFC 8032 and Wycheproof vectors on
the psa leg (`security_noise_test`, `ed25519_test`).
