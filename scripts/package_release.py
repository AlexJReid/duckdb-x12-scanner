#!/usr/bin/env python3
"""Sign the CI artifacts and package a DuckDB extension repository."""

import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import zipfile


def sign(binary: bytes, key: Path, public_key: Path) -> bytes:
    if len(binary) < 512 or binary[-256:] != bytes(256):
        raise SystemExit("Expected a DuckDB extension with an empty signature slot")
    payload = binary[:-256]
    chunk_size = 1024 * 1024
    digest = hashlib.sha256()
    for offset in range(0, len(payload), chunk_size):
        digest.update(hashlib.sha256(payload[offset:offset + chunk_size]).digest())

    signature = subprocess.run(
        ["openssl", "pkeyutl", "-sign", "-inkey", key, "-passin", "pass:",
         "-pkeyopt", "digest:sha256"],
        input=digest.digest(), stdout=subprocess.PIPE, check=True,
    ).stdout
    if len(signature) != 256:
        raise SystemExit("DuckDB extension signing requires a 2048-bit RSA key")
    signature_path = key.parent / "extension.sig"
    signature_path.write_bytes(signature)
    subprocess.run(
        ["openssl", "pkeyutl", "-verify", "-pubin", "-inkey", public_key,
         "-sigfile", signature_path, "-pkeyopt", "digest:sha256"],
        input=digest.digest(), check=True,
    )
    return payload + signature


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("duckdb_version")
    parser.add_argument("platforms", nargs="+")
    args = parser.parse_args()

    private_key = os.environ.pop("DUCKDB_EXTENSION_SIGNING_PK", "")
    if not private_key.strip():
        raise SystemExit("Set the DUCKDB_EXTENSION_SIGNING_PK secret before tagging a release")

    release = Path("release")
    repository = release / "repository"
    metadata = repository / ".well-known" / "duckdb-extension-repo.json"
    metadata.parent.mkdir(parents=True)

    with tempfile.TemporaryDirectory() as temp:
        key = Path(temp) / "signing.pem"
        key.touch(mode=0o600)
        key.write_text(private_key.rstrip() + "\n", encoding="ascii")
        public_key = Path(temp) / "public.pem"
        subprocess.run(
            ["openssl", "rsa", "-in", key, "-passin", "pass:", "-pubout", "-out", public_key],
            check=True,
        )
        metadata.write_text(
            json.dumps({"signature_keys": [public_key.read_text(encoding="ascii")]}) + "\n",
            encoding="utf-8",
        )

        for platform in args.platforms:
            artifact_dir = f"x12_scanner-v{args.duckdb_version}-extension-{platform}"
            artifact = Path("artifacts") / artifact_dir / "x12_scanner.duckdb_extension"
            signed = sign(artifact.read_bytes(), key, public_key)
            archive = release / f"x12_scanner-{platform}.duckdb_extension.zip"
            with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as output:
                output.writestr("x12_scanner.duckdb_extension", signed)
            destination = repository / f"v{args.duckdb_version}" / platform
            destination.mkdir(parents=True)
            with gzip.open(destination / "x12_scanner.duckdb_extension.gz", "wb") as output:
                output.write(signed)


if __name__ == "__main__":
    main()
