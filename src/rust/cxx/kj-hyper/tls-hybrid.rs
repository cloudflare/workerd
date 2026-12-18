// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use kj_rs::KjOwn;
use rustls::Error;
use rustls::NamedGroup;
use rustls::PeerMisbehaved;
use rustls::ProtocolVersion;
use rustls::crypto::ActiveKeyExchange;
use rustls::crypto::CompletedKeyExchange;
use rustls::crypto::SharedSecret;
use rustls::crypto::SupportedKxGroup;
use rustls::crypto::ring::kx_group::X25519;
use rustls::ffdhe_groups::FfdheGroup;

use crate::ffi::MlKem768Key;
use crate::ffi::mlkem768_generate;

pub(super) const KEM_PUBLIC_KEY_LEN: usize = 1184;
pub(super) const KEM_CIPHERTEXT_LEN: usize = 1088;
pub(super) const KEM_SECRET_LEN: usize = 32;
pub(super) const X25519_LEN: usize = 32;

// X25519MLKEM768 encodes the ML-KEM component first in both shares and the shared secret.
pub(super) static X25519MLKEM768: Hybrid = Hybrid;

#[derive(Debug)]
pub(super) struct Hybrid;

impl SupportedKxGroup for Hybrid {
    fn start(&self) -> Result<Box<dyn ActiveKeyExchange>, Error> {
        let classical = X25519.start()?;
        let mut share = [0; KEM_PUBLIC_KEY_LEN + X25519_LEN];
        let (kem_share, classical_share) = share.split_at_mut(KEM_PUBLIC_KEY_LEN);
        let kem = mlkem768_generate(kem_share);
        classical_share.copy_from_slice(classical.pub_key());
        Ok(Box::new(Active {
            kem,
            classical,
            share,
        }))
    }

    fn start_and_complete(&self, _: &[u8]) -> Result<CompletedKeyExchange, Error> {
        Err(Error::General(
            "X25519MLKEM768 is only configured for TLS clients".into(),
        ))
    }

    fn name(&self) -> NamedGroup {
        NamedGroup::X25519MLKEM768
    }

    fn usable_for_version(&self, version: ProtocolVersion) -> bool {
        version == ProtocolVersion::TLSv1_3
    }

    fn ffdhe_group(&self) -> Option<FfdheGroup<'static>> {
        None
    }
}

struct Active {
    kem: KjOwn<MlKem768Key>,
    classical: Box<dyn ActiveKeyExchange>,
    share: [u8; KEM_PUBLIC_KEY_LEN + X25519_LEN],
}

impl ActiveKeyExchange for Active {
    fn complete(self: Box<Self>, peer_share: &[u8]) -> Result<SharedSecret, Error> {
        let (ciphertext, classical_share) = split_share(peer_share, KEM_CIPHERTEXT_LEN)?;
        let classical = self.classical.complete(classical_share)?;
        let mut secret = vec![0; KEM_SECRET_LEN + X25519_LEN];
        let (kem_secret, classical_secret) = secret.split_at_mut(KEM_SECRET_LEN);
        if !self.kem.decapsulate(ciphertext, kem_secret) {
            return Err(PeerMisbehaved::InvalidKeyShare.into());
        }
        classical_secret.copy_from_slice(classical.secret_bytes());
        Ok(SharedSecret::from(secret))
    }

    fn hybrid_component(&self) -> Option<(NamedGroup, &[u8])> {
        Some((NamedGroup::X25519, self.classical.pub_key()))
    }

    fn complete_hybrid_component(
        self: Box<Self>,
        peer_share: &[u8],
    ) -> Result<SharedSecret, Error> {
        self.classical.complete(peer_share)
    }

    fn pub_key(&self) -> &[u8] {
        &self.share
    }

    fn group(&self) -> NamedGroup {
        NamedGroup::X25519MLKEM768
    }

    fn ffdhe_group(&self) -> Option<FfdheGroup<'static>> {
        None
    }
}

pub(super) fn split_share(share: &[u8], kem_len: usize) -> Result<(&[u8], &[u8]), Error> {
    if share.len() != kem_len + X25519_LEN {
        return Err(PeerMisbehaved::InvalidKeyShare.into());
    }
    Ok(share.split_at(kem_len))
}
