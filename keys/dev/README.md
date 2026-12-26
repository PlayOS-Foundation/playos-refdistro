# PlayOS development signing keys (Sprint 12)

These keys are **development only**. Production signing uses an
HSM-backed key and is explicitly post-MVP (see
`playos-spec/src/security-model.md` and `Sprint-12.md` T9).

| File | Purpose | Private? |
|---|---|---|
| `efi-signing-key.pem`  | EFI/UEFI Secure Boot signing (used by `scripts/sign-efi.sh` with `sbsign`) | yes — dev only |
| `efi-signing-cert.pem` | Self-signed certificate matching the key; enroll with `mokutil`/firmware to trust dev-signed `BOOTX64.EFI` | no |
| `manifest-key.pub`     | Ed25519 public key embedded in `playos-init` (`src/security/game_key.h`) for warn-only manifest verification | no |
| `manifest-key.sec`     | Ed25519 seed (hex) used by `scripts/sign-manifest.sh` | yes — dev only |
| `update-key.pub`       | Ed25519 public key embedded in `playos-init` (`include/playos-init/update_key.h`) for `playosb-3` bundle verification (S23.1) | no |
| `update-key.sec`       | Ed25519 seed (hex) used by `create-update-bundle.sh` to sign the v3 bundle header | yes — dev only |

The **update key is separate from the manifest key on purpose**: a compromise of game-manifest
signing must not be able to sign an OS image (Sprint 23, decision 2). Generate it with
`scripts/gen-update-key.sh` (it refuses to overwrite) and then
`scripts/embed-update-key.sh` to refresh the public half compiled into init.

**`.gpk` packages (Sprint 93)** reuse the manifest dev key: `playos pkg package --key
playos-refdistro/keys/dev/manifest-key.sec` produces packages that `playos pkg verify`
accepts with the default embedded dev public key (`game_key.h` / `manifest-key.pub`).
Store catalog keys (`store.key.sec` / `store.key.pub`) are separate and generated per
store with `playos store keygen`/`store init`; see `playos-tools/docs/packaging.md`.

Regenerate (dev keys only):

```sh
openssl req -x509 -newkey rsa:2048 \
    -keyout keys/dev/efi-signing-key.pem \
    -out keys/dev/efi-signing-cert.pem \
    -days 3650 -nodes -subj "/CN=PlayOS Development EFI Signing Key/O=PlayOS/OU=Development"
# manifest key: 32 random bytes; update playos-init/src/security/game_key.h
# with the derived public key after generating.
```

Never copy these keys into production images or CI artifacts that ship to
users; production signing stays on the HSM (post-MVP).
