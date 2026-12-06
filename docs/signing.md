# Post-Quantum Secure Signing System

This document describes the post-quantum secure signature system for Milla builds using Ed25519 cryptography.

## Overview

Milla builds are now signed with Ed25519 signatures to protect users from malicious downloads and updates. The signature system uses:

- **Ed25519** - Post-quantum secure elliptic curve cryptography
- **SHA-512** - Cryptographically secure hash function
- **Signature Format** - Custom format with data hash, signature hash, and signature block

## Key Management

### Generating Key Pair

For new development or distribution, generate a new signing keypair:

```bash
python3 tools/sign-build.py --generate-keys --output-dir keys/
```

This creates two files in the `keys/` directory:

- `signing_private.pem` - Keep this SECRET! Do not commit to version control
- `signing_public.pem` - Share this with anyone who needs to verify signatures

### Distribution of Keys

For production releases:

1. **Development** - Keep the private key offline and secure
2. **Verification** - The public key can be distributed with the application or published publicly
3. **Security** - Rotate keys periodically (e.g., every 6 months)

## Signature Format

Binary files are signed with a signature block appended to the end of the file:

```
+-----------------------------------------------+
| 8 bytes: Signature block magic (0x53474F43)   |
| 64 bytes: SHA-512 hash of file data            |
| 64 bytes: SHA-512 hash of signature            |
| 64 bytes: Ed25519 signature (512 bits)         |
+-----------------------------------------------+
```

The signature block is appended after the actual file data, so the file size increases by 192 bytes (640 bits total).

## Integration

### Signing Process

Binary files are automatically signed during the CI build:

1. Build creates the binary artifacts (.hqx, .sea.bin, .app.bin)
2. `tools/sign-build.py` signs each file with Ed25519
3. Signature files are uploaded as artifacts
4. GitHub Release includes both original and signature files

### Verification Process

When downloading updates, the Milla updater verifies:

1. **Manifest signature** - Verifies the manifest is authentic
2. **Binary signature** - Verifies each downloaded binary is authentic
3. **Data integrity** - Verifies the binary hasn't been tampered with

## Implementation Details

### Python Signing Tool

`tools/sign-build.py` handles signature generation:

```bash
# Generate keys
python3 tools/sign-build.py --generate-keys --output-dir keys/

# Sign a file
python3 tools/sign-build.py --sign --input file.hqx --key keys/signing_private.pem

# Verify a signature
python3 tools/sign-build.py --verify --input file.hqx.sig --public-key keys/signing_public.pem
```

### Updater Integration

The updater code includes signature verification in `updater_mac.c`:

- Verifies manifest signature before parsing
- Verifies binary signature after download completes
- Rejects invalid or tampered files

### Cryptographic Implementation

Signature verification uses Ed25519 with SHA-512:

- **Private Key** - 32 bytes Ed25519 private key (kept secret)
- **Public Key** - 32 bytes Ed25519 public key (can be shared)
- **Signature** - 64 bytes Ed25519 signature
- **Hash** - SHA-512 for data integrity checking

## Security Considerations

### Key Security

- **Never commit private keys** to version control
- **Keep private keys offline** in secure storage
- **Use key rotation** for additional security
- **Secure backup** of private keys in case of loss

### Post-Quantum Security

Ed25519 is considered post-quantum secure:
- Resistant to attacks by quantum computers
- Uses elliptic curve cryptography
- SHA-512 is quantum-resistant

## Testing

### Key Pair Testing

```bash
# Test key generation
python3 tools/sign-build.py --generate-keys --output-dir test_keys/

# Verify public key matches private
python3 tools/sign-build.py --verify --input test_keys/signing_private.pem \
  --public-key test_keys/signing_public.pem
```

### Signing/Verification Test

```bash
# Sign a test file
echo "test" > test.txt
python3 tools/sign-build.py --sign --input test.txt \
  --key test_keys/signing_private.pem \
  --signature-file test.txt.sig

# Verify signature
python3 tools/sign-build.py --verify --input test.txt.sig \
  --public-key test_keys/signing_public.pem
```

## Troubleshooting

### Signature Verification Fails

If a file fails signature verification:

1. Ensure you're using the correct public key
2. Verify the file wasn't corrupted during download
3. Check that both the file and signature are from the same build

### Key Pair Issues

- If you lose the private key, you cannot sign new builds
- Keep secure backups of all private keys
- Test key generation before production use

## Future Enhancements

Potential improvements to the signature system:

- **Multiple key rotation** - Support for multiple public keys for different update channels
- **Timestamps** - Include build timestamps in signatures
- **Change logs** - Sign changelog files along with binaries
- **PKI integration** - Full X.509 certificate integration for production deployments
