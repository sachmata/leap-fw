# Stock firmware images (not distributed)

The decrypted stock images are Leap Motion / Cypress code and are not part of this repository.
`SHA256SUMS` pins the exact files the research notes, tools and tests refer to.

To regenerate them, decrypt the `.dat` firmware blobs shipped with Leap's `leapuvc` recovery tools
into this directory with `tools/decrypt_fw.py` (see its `--help`), name them as in `SHA256SUMS`,
and check:

```sh
cd firmware/stock && sha256sum -c SHA256SUMS
```

Tests that need these images (`tests/test_fx3img.py`) are skipped when they are missing.
