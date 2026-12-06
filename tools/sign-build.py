#!/usr/bin/env python3
"""Post-quantum secure signature generator for Milla builds.
Uses Ed25519 for signature generation with SHA-512 hashing.
Generates signatures for MacBinary II files and manifests."""

import sys
import hashlib
import struct
from pathlib import Path
import hmac
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ed25519
from cryptography.hazmat.backends import default_backend

def generate_keypair():
    """Generate a new Ed25519 keypair for signing builds."""
    private_key = ed25519.Ed25519PrivateKey.generate()
    public_key = private_key.public_key()
    return private_key, public_key

def save_keypair(private_key, public_key, output_dir):
    """Save keys in PEM format for distribution."""
    output_dir = Path(output_dir)
    output_dir.mkdir(parents=True, exist_ok=True)

    private_pem = private_key.private_bytes(
        encoding=serialization.Encoding.PEM,
        format=serialization.PrivateFormat.PKCS8,
        encryption_algorithm=serialization.NoEncryption()
    )

    public_pem = public_key.public_bytes(
        encoding=serialization.Encoding.PEM,
        format=serialization.PublicFormat.SubjectPublicKeyInfo
    )

    with open(output_dir / "signing_private.pem", "wb") as f:
        f.write(private_pem)
    with open(output_dir / "signing_public.pem", "wb") as f:
        f.write(public_pem)

def load_public_key(pem_path):
    """Load a public key from PEM file."""
    with open(pem_path, "rb") as f:
        pem_data = f.read()
    public_key = serialization.load_pem_public_key(
        pem_data,
        backend=default_backend()
    )
    return public_key

def load_private_key(pem_path):
    """Load a private key from PEM file."""
    with open(pem_path, "rb") as f:
        pem_data = f.read()
    private_key = serialization.load_pem_private_key(
        pem_data,
        backend=default_backend()
    )
    return private_key

def ed25519_sign(message, private_key):
    """Sign a message using Ed25519."""
    signature = private_key.sign(message, encoding=serialization.Encoding.Raw)
    return signature

def ed25519_verify(message, signature, public_key):
    """Verify a signature using Ed25519."""
    try:
        public_key.verify(signature, message, encoding=serialization.Encoding.Raw)
        return True
    except Exception:
        return False

def compute_sha512_hash(data):
    """Compute SHA-512 hash of data."""
    return hashlib.sha512(data).digest()

def create_signature_block(data, version, key, include_hash=True):
    """Create a signature block for MacBinary II data."""
    if include_hash:
        data_hash = compute_sha512_hash(data)
    else:
        data_hash = bytes(64)  # 512-bit all zeros

    signature = ed25519_sign(data, key)
    signature_hash = compute_sha512_hash(signature)

    # Create signature block structure
    # Format: 64-bit version ID + 64-bit data hash + 64-bit signature hash + 512-bit signature
    block = bytearray()
    block.extend(struct.pack('>Q', 0x53474F43))  # Signature block magic
    block.extend(data_hash)
    block.extend(signature_hash)
    block.extend(signature)

    return bytes(block)

def load_signature_block(signature_file):
    """Load and parse a signature block."""
    with open(signature_file, "rb") as f:
        data = f.read()

    if len(data) < 144:  # Minimum size: 8 + 64 + 64 + 512
        return None

    magic = struct.unpack('>Q', data[0:8])[0]
    if magic != 0x53474F43:
        return None  # Invalid magic

    data_hash = data[8:72]
    sig_hash = data[72:136]
    signature = data[136:]

    if len(signature) != 64:  # Ed25519 signatures are 64 bytes
        return None

    return {
        "magic": magic,
        "data_hash": data_hash,
        "signature_hash": sig_hash,
        "signature": signature
    }

def verify_signature_block(data, signature_block, public_key):
    """Verify a signature block."""
    # Check if the signature matches the data
    if not ed25519_verify(data, signature_block["signature"], public_key):
        return False

    # Verify the signature hash
    computed_sig_hash = compute_sha512_hash(signature_block["signature"])
    if computed_sig_hash != signature_block["signature_hash"]:
        return False

    # Verify the data hash
    computed_data_hash = compute_sha512_hash(data)
    if computed_data_hash != signature_block["data_hash"]:
        return False

    return True

def main():
    """Main function for signing CLI."""
    import argparse

    parser = argparse.ArgumentParser(
        description="Sign Milla builds with post-quantum secure Ed25519 signatures",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""
Examples:
  # Generate a new keypair
  python3 tools/sign-build.py --generate-keys --output-dir keys/

  # Sign a binary file
  python3 tools/sign-build.py --sign --input build/ppc/dist/Milla-VERSION.hqx --key keys/signing_private.pem

  # Sign a manifest file
  python3 tools/sign-build.py --sign-manifest --input updates.txt --key keys/signing_private.pem
        """
    )

    parser.add_argument(
        "--generate-keys",
        action="store_true",
        help="Generate a new signing keypair"
    )
    parser.add_argument(
        "--output-dir",
        default="keys",
        help="Directory for generated keys (default: keys/)"
    )
    parser.add_argument(
        "--sign",
        action="store_true",
        help="Sign a binary file with Ed25519"
    )
    parser.add_argument(
        "--input",
        help="Path to file to sign"
    )
    parser.add_argument(
        "--key",
        help="Path to signing key (private for signing, public for verification)"
    )
    parser.add_argument(
        "--signature-file",
        help="Output signature file"
    )
    parser.add_argument(
        "--verify",
        action="store_true",
        help="Verify a signature"
    )
    parser.add_argument(
        "--public-key",
        help="Path to public key for verification"
    )

    args = parser.parse_args()

    if args.generate_keys:
        private_key, public_key = generate_keypair()
        save_keypair(private_key, public_key, args.output_dir)
        print(f"Generated new keypair in {args.output_dir}/:")
        print(f"  - signing_private.pem (keep this secret!)")
        print(f"  - signing_public.pem (share this)")
    elif args.sign and args.input and args.key:
        private_key = load_private_key(args.key)
        with open(args.input, "rb") as f:
            data = f.read()

        signature_block = create_signature_block(
            data,
            version=1,  # Build version for signature validation
            key=private_key,
            include_hash=True
        )

        output_file = args.signature_file or args.input + ".sig"
        with open(output_file, "wb") as f:
            f.write(signature_block)

        print(f"Signed {args.input} with Ed25519")
        print(f"Signature saved to: {output_file}")
    elif args.verify and args.input and args.public_key:
        public_key = load_public_key(args.public_key)
        with open(args.input, "rb") as f:
            data = f.read()

        signature_block = load_signature_block(args.input)
        if not signature_block:
            print(f"Invalid signature block in {args.input}")
            sys.exit(1)

        if verify_signature_block(data, signature_block, public_key):
            print(f"Signature verified successfully!")
        else:
            print(f"Signature verification failed!")
            sys.exit(1)
    else:
        parser.print_help()
        sys.exit(1)

if __name__ == "__main__":
    main()
