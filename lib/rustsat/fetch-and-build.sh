#!/bin/bash

source ../base-build-functions.sh
dirname="rustsat"

branchorcommit="17a79f5f6d2d11dc415c943c21f238c9d984bda9"
fetch_and_extract $dirname Cargo.toml https://github.com/domschrei/rustsat/archive/${branchorcommit}.zip

# The upstream rust-toolchain.toml pins an exact Rust version, which makes rustup
# require (and possibly download) exactly that toolchain. We only need a minimum.
rm -f rust-toolchain.toml
minrustversion="1.81.0"
rustversion=$(rustc --version | awk '{print $2}')
if [ "$(printf '%s\n' "$minrustversion" "$rustversion" | sort -V | head -n1)" != "$minrustversion" ]; then
    echo "[$dirname] ERROR: Rust >= $minrustversion required, found $rustversion"
    exit 1
fi

echo "[$dirname] Building ..."
cd capi
if [ ! -d vendor ]; then
    cargo vendor
    mkdir -p .cargo
    echo '[source.crates-io]'                   >> .cargo/config.toml
    echo 'replace-with = "vendored-sources"'    >> .cargo/config.toml
    echo ''                                     >> .cargo/config.toml
    echo '[source.vendored-sources]'            >> .cargo/config.toml
    echo 'directory = "vendor"'                 >> .cargo/config.toml
fi
cargo build --release --offline
cd ..
echo "[$dirname] Build complete"
