#!/usr/bin/env bash
# Generate signing keys for CI builds
# This script should be run during CI setup to create signing keys

set -e

mkdir -p keys
python3 tools/sign-build.py --generate-keys --output-dir keys/
echo "Generated signing keys:"
ls -lh keys/*.pem
echo ""
echo "Important: The private key (signing_private.pem) is used for signing builds."
echo "The public key (signing_public.pem) can be shared or embedded in the application."
