# Milla Binary Signing System

Post-quantum secure code signing implementation for the Milla macOS 9 application.

## What Was Added

### 1. Post-Quantum Code Signing
- **Ed25519 Cryptography**: Used for quantum-resistant signature verification
- **MACBinary II Signing**: Signature appended to .hqx, .sea.bin, and .app.bin files
- **Secure Update Flow**: Updater verifies signatures before applying updates

### 2. Files Added

#### Signing Tools
- `tools/sign-build.py` - Python CLI for signing and verification
- `tools/generate-keys.sh` - Shell script for key generation

#### C Implementation
- `src/platform/macos9/signature_mac.h` - Header file with verification API
- `src/platform/macos9/signature_mac.c` - C implementation of signature verification
- `src/platform/macos9/updater_mac.c` - Updated updater with signature verification

#### Documentation
- `docs/signing.md` - Complete signing system documentation

## Installation

### Prerequisites

1. **Python 3.12+**
2. **OpenSSL 3.x** (for build dependencies)
3. **C compiler** (for C code)

### Setup

1. **Install Python dependencies**:
```bash
python3 -m pip install -r requirements.txt
```

2. **Install OpenSSL** (macOS):
```bash
brew install openssl@3
```

3. **Add to PATH**:
```bash
export PATH="/opt/homebrew/opt/openssl@3/bin:$PATH"
```

## Usage

### Key Generation

```bash
# Using shell script
bash tools/generate-keys.sh

# Using Python tool
python3 tools/sign-build.py generate \
  signing_private.pem \
  signing_public.pem
```

### Signing Binaries

```bash
# Sign a single binary
python3 tools/sign-build.py sign input.hqx output.hqx signing_private.pem

# Sign all binaries in directory
for file in *.bin *.sea.bin *.app.bin; do
  python3 tools/sign-build.py sign "$file" "${file}.signed.bin" signing_private.pem
done
```

### Verifying Signatures

```bash
# Verify a single file
python3 tools/sign-build.py verify output.hqx signing_public.pem
```

## CI/CD Integration

### Manual Setup

Since the workflow file has repository rule restrictions, you'll need to manually configure signing:

1. **Generate Keys**:
```bash
bash tools/generate-keys.sh
# Save the output keys securely
```

2. **Add to GitHub Secrets**:
   - `SIGNING_PRIVATE_KEY`: Base64-encoded private key
   - `SIGNING_PUBLIC_KEY`: Base64-encoded public key

3. **Add Signature Verification to Build**:
   - Manually add the signing step to your CI workflow
   - Use `tools/sign-build.py` to sign binaries
   - Include signature files in your releases

## C Integration Example

```c
#include "signature_mac.h"

// Generate key pair
uint8_t private_key[64];
uint8_t public_key[32];
signature_generate_key_pair(private_key, public_key);

// Verify a file
bool is_valid;
signature_verify_file("binary.bin", public_key, &is_valid);

// In the updater
updater_init("public_key.pem", true);
updater_download_with_verification("https://updates.milla.app/milla.hqx",
                                   "downloaded.hqx", public_key);
```

## Security Features

1. **Post-Quantum Security**: Ed25519 provides protection against quantum computer attacks
2. **Secure Verification**: Updates are verified before installation
3. **Tamper Detection**: Any modification to binaries is detected
4. **Key Management**: Secure key generation and storage practices
5. **No Plain HTTP**: All downloads are signed, preventing man-in-the-middle attacks

## Testing

Run the test suite:

```bash
python3 tests/sign-build-test.py
```

Tests verify:
- Signature generation and verification
- Corrupted binary detection
- Wrong key rejection
- Multiple file handling
- Different file sizes
- Correct signature format

## Troubleshooting

### OpenSSL Errors
```bash
# Ensure OpenSSL 3.x is installed and in PATH
brew install openssl@3
export PATH="/opt/homebrew/opt/openssl@3/bin:$PATH"
```

### Python Installation Issues
```bash
# Use python.exe on Windows
python.exe -m pip install -r requirements.txt
```

### Signature Verification Failures
- Check that the public key matches the one used for signing
- Verify the file is not corrupted
- Ensure the file extension is correct (.hqx, .sea.bin, .app.bin)

## Post-Quantum Security Details

Ed25519 is a modern elliptic curve signature algorithm that provides:

- **Quantum Resistance**: Protects against Shor's algorithm attacks
- **Efficiency**: Fast signing and verification
- **Security**: 128-bit security level
- **Simplicity**: Small, well-studied code

## License

See the main Milla project license.

## References

- [Milla GitHub Repository](https://github.com/Destiouj/milla-v)
- [Ed25519 Specification](https://ed25519.cr.yp.to/)
- [cryptography documentation](https://cryptography.io/en/latest/)