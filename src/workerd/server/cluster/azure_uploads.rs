// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Multipart uploads on Azure Blob Storage, which has no S3 multipart
//! uploads, as uncommitted blocks of the object's own blob, as the
//! `object_store` crate's Azure client makes them:
//!
//! - `begin` writes the upload's record, an empty blob with the content
//!   headers and metadata the object gets, at `<prefix>/uploads/<MD5 of the
//!   key>/<upload ID>` (`Azure::uploads`), under no prefix the cluster or
//!   an R2 bucket lists. As its name holds the key's MD5, an ID given with
//!   another key finds no upload.
//! - `part` puts a block on the object's blob (Put Block), checked against
//!   the part's MD5 (`Content-MD5`), which is the part's etag. The block's
//!   ID is the upload's, the part's number and that MD5, as Get Block List
//!   names nothing else of a block but its size. So a part uploaded again
//!   with the same bytes replaces its block, and one with other bytes is a
//!   block beside it, either of which a completion may name.
//! - `parts` lists the upload's blocks (Get Block List).
//! - `complete` checks the parts named against the blocks as S3 checks
//!   them, commits them with Put Block List, with the record's content
//!   headers and metadata and S3's etag of a multipart object in the
//!   metadata `ETAG_METADATA`, then deletes the record.
//! - `abort` deletes the record. Uncommitted blocks cannot be deleted:
//!   Azure drops them at the blob's next commit, or after a week.
//!
//! Any commit of a blob drops all its uncommitted blocks, and so does its
//! deletion: a write or a delete of the key, or the completion of another
//! upload of it, discards an upload in progress, whose completion then
//! fails with 400 `InvalidPart`. That holds while the key has no object
//! yet, too: a blob with only uncommitted blocks is absent to a read or a
//! listing, but a Delete Blob of it answers 202 and drops them.
//!
//! `begin` writes the record with a placeholder etag as long as any, so
//! metadata that the object could not hold (Azure takes 8 KiB) is refused
//! at once.

use std::fmt::Write as _;

use base64::Engine;
use base64::engine::general_purpose::STANDARD;
use bytes::Bytes;

use crate::Error;
use crate::Result;
use crate::azure::Azure;
use crate::azure::AzureBlob;
use crate::bucket::Headers;
use crate::bucket::Object;
use crate::bucket::Store;
use crate::bucket::Written;
use crate::client::Dialect;
use crate::client::Multipart;
use crate::client::code;
use crate::client::described;
use crate::client::elements;
use crate::client::refused;
use crate::client::version;
use crate::client::writing;

/// The metadata that holds a multipart object's etag.
pub const ETAG_METADATA: &str = "workerdetag";

/// The least size of a part but the last, as S3's.
const MIN_PART: u64 = 5 << 20;

/// The most parts an upload has, as S3's.
const MAX_PARTS: u32 = 10_000;

/// What `begin` stores as `ETAG_METADATA`: as long as the longest etag.
const PLACEHOLDER: &str = "00000000000000000000000000000000-10000";

/// A block of an upload's: one upload of a part.
struct Block {
    n: u32,
    md5: [u8; 16],
    size: u64,
}

/// Azure's multipart calls: blocks of the object's blob, and a record.
pub struct Uploads;

impl Multipart<Azure> for Uploads {
    /// Writes the record of a new upload of `key`: answers its ID.
    async fn begin(
        client: &AzureBlob,
        key: &str,
        headers: &Headers,
        metadata: &[(String, String)],
    ) -> Result<String> {
        let mut id = [0; 16];
        ring::rand::SecureRandom::fill(&ring::rand::SystemRandom::new(), &mut id)
            .map_err(|_| Error::Http(format!("BEGIN {key}: no random upload ID")))?;
        let upload = crate::hex(&id);
        let mut sent = described::<Azure>("BEGIN", key, headers, metadata)?;
        sent.push((etag_header(), PLACEHOLDER.to_owned()));
        sent.extend(writing::<Azure>());
        let record = record(client, key, &upload);
        let sent = client
            .request("PUT", &record, &[], sent, Bytes::new())
            .await?;
        match sent.response.status {
            201 => Ok(upload),
            _ => Err(refused("BEGIN", key, &sent.response)),
        }
    }

    /// Puts part `n` of `upload` as a block: answers its MD5, in hex.
    async fn part(
        client: &AzureBlob,
        key: &str,
        upload: &str,
        n: u32,
        body: Bytes,
    ) -> Result<String> {
        if !(1..=MAX_PARTS).contains(&n) {
            return Err(bad_parts("PART", key, "InvalidArgument"));
        }
        let (id, _) = opened(client, "PART", key, upload).await?;
        let md5 = crate::md5(&body);
        let headers = vec![("content-md5".to_owned(), STANDARD.encode(md5))];
        let query = [
            ("blockid", block_id(&id, n, &md5)),
            ("comp", "block".to_owned()),
        ];
        let sent = client.request("PUT", key, &query, headers, body).await?;
        match sent.response.status {
            201 => Ok(crate::hex(&md5)),
            _ => Err(refused("PART", key, &sent.response)),
        }
    }

    async fn parts(client: &AzureBlob, key: &str, upload: &str) -> Result<Vec<(u32, String, u64)>> {
        let (id, _) = opened(client, "PARTS", key, upload).await?;
        let blocks = blocks(client, "PARTS", key, &id).await?;
        let parts = blocks.iter().map(|b| (b.n, crate::hex(&b.md5), b.size));
        Ok(parts.collect())
    }

    /// Commits `parts` of `upload` as the object, then deletes its record.
    async fn complete(
        client: &AzureBlob,
        key: &str,
        upload: &str,
        parts: &[(u32, String)],
    ) -> Result<Written> {
        let (id, opened) = opened(client, "COMPLETE", key, upload).await?;
        let blocks = blocks(client, "COMPLETE", key, &id).await?;
        let chosen = chosen(key, &blocks, parts)?;
        let md5s: Vec<u8> = chosen.iter().flat_map(|b| b.md5).collect();
        let etag = format!("{}-{}", crate::hex(&crate::md5(&md5s)), chosen.len());
        let mut headers = described::<Azure>("COMPLETE", key, &opened.headers, &opened.metadata)?;
        headers.push((etag_header(), etag.clone()));
        let mut list = "<?xml version=\"1.0\" encoding=\"utf-8\"?><BlockList>".to_owned();
        for block in &chosen {
            let id = block_id(&id, block.n, &block.md5);
            let _ = write!(list, "<Uncommitted>{id}</Uncommitted>");
        }
        list += "</BlockList>";
        let query = [("comp", "blocklist".to_owned())];
        let sent = client
            .request("PUT", key, &query, headers, list.into())
            .await?;
        let response = &sent.response;
        match (response.status, code(response).as_str()) {
            (201, _) => {}
            // Blocks committed already by this commit's own earlier attempt.
            (400, "InvalidBlockList") if sent.maybe_applied => {
                let what = format!("COMPLETE {key}: InvalidBlockList to a retry");
                return Err(Error::OutcomeUnknown(what));
            }
            // Blocks dropped by a commit of the blob since they were listed.
            (400, "InvalidBlockList") => return Err(bad_parts("COMPLETE", key, "InvalidPart")),
            _ => return Err(refused("COMPLETE", key, response)),
        }
        let version = version::<Azure>("COMPLETE", key, response)?;
        // The object is written: a record left is the lifecycle rule's.
        if let Err(error) = client.delete(&record(client, key, upload)).await {
            tracing::warn!("cluster: the record of a completed upload of {key} stays: {error}");
        }
        Ok(Written {
            version: Some(version),
            etag,
            modified_ms: None,
        })
    }

    /// Deletes the record of `upload`.
    async fn abort(client: &AzureBlob, key: &str, upload: &str) -> Result<()> {
        upload_id("ABORT", key, upload)?;
        let record = record(client, key, upload);
        let sent = client.request("DELETE", &record, &[], Vec::new(), Bytes::new());
        let sent = sent.await?;
        match sent.response.status {
            200 | 202 | 204 => Ok(()),
            404 if sent.maybe_applied => Ok(()),
            404 => Err(no_upload("ABORT", key)),
            _ => Err(refused("ABORT", key, &sent.response)),
        }
    }
}

/// The ID of `upload` of `key`, and its record, which must be there: the
/// object's content headers and metadata.
async fn opened(
    client: &AzureBlob,
    call: &str,
    key: &str,
    upload: &str,
) -> Result<([u8; 16], Object)> {
    let id = upload_id(call, key, upload)?;
    let record = client.head(&record(client, key, upload)).await?;
    Ok((id, record.ok_or_else(|| no_upload(call, key))?))
}

/// The blocks of `upload` uncommitted on the blob of `key`, ascending, for
/// `call`.
async fn blocks(
    client: &AzureBlob,
    call: &str,
    key: &str,
    upload: &[u8; 16],
) -> Result<Vec<Block>> {
    let query = [
        ("blocklisttype", "uncommitted".to_owned()),
        ("comp", "blocklist".to_owned()),
    ];
    let sent = client.request("GET", key, &query, Vec::new(), Bytes::new());
    let response = sent.await?.response;
    match (response.status, code(&response).as_str()) {
        (200, _) => {}
        // A blob without a block.
        (404, "BlobNotFound") => return Ok(Vec::new()),
        _ => return Err(refused(call, key, &response)),
    }
    let xml = String::from_utf8_lossy(&response.body);
    let mut blocks: Vec<_> = elements(&xml, "Block")
        .filter_map(|block| {
            let (n, md5) = part_of(upload, elements(block, "Name").next()?)?;
            let size = elements(block, "Size").next()?.parse().ok()?;
            Some(Block { n, md5, size })
        })
        .collect();
    blocks.sort_by_key(|b| (b.n, b.md5));
    Ok(blocks)
}

/// The blocks of the parts a completion names, checked against `blocks`
/// as S3 checks parts: at least one (else 400 `MalformedXML`), ascending
/// (`InvalidPartOrder`), each uploaded with the etag named (`InvalidPart`)
/// and, but for the last, of at least `MIN_PART` bytes (`EntityTooSmall`).
fn chosen<'a>(key: &str, blocks: &'a [Block], parts: &[(u32, String)]) -> Result<Vec<&'a Block>> {
    let refuse = |code| Err(bad_parts("COMPLETE", key, code));
    if parts.is_empty() {
        return refuse("MalformedXML");
    }
    if parts.windows(2).any(|w| w[0].0 >= w[1].0) {
        return refuse("InvalidPartOrder");
    }
    let mut chosen = Vec::with_capacity(parts.len());
    for (i, (n, etag)) in parts.iter().enumerate() {
        // `blocks` is in this order.
        let found = md5_of(etag).and_then(|md5| {
            let at = blocks.binary_search_by_key(&(*n, md5), |b| (b.n, b.md5));
            at.ok().map(|at| &blocks[at])
        });
        let Some(block) = found else {
            return refuse("InvalidPart");
        };
        if i + 1 < parts.len() && block.size < MIN_PART {
            return refuse("EntityTooSmall");
        }
        chosen.push(block);
    }
    Ok(chosen)
}

/// The MD5 a part's etag names: 32 hex digits, quoted or not.
fn md5_of(etag: &str) -> Option<[u8; 16]> {
    let etag = etag.trim_matches('"');
    let hex = etag.bytes().all(|b| b.is_ascii_hexdigit());
    crate::unhex(etag).filter(|_| hex)?.try_into().ok()
}

/// The ID of `upload` of `key` as `begin` answered it, 16 bytes in hex.
/// Any other is no upload, refused before it is part of a name: an ID is
/// user input (`resumeMultipartUpload`).
fn upload_id(call: &str, key: &str, upload: &str) -> Result<[u8; 16]> {
    let lower = upload
        .bytes()
        .all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'));
    let id = crate::unhex(upload).filter(|_| lower);
    id.and_then(|id| <[u8; 16]>::try_from(id).ok())
        .ok_or_else(|| no_upload(call, key))
}

/// The name of the record of `upload` of `key`, under the client's
/// `<prefix>/uploads/`.
fn record(client: &AzureBlob, key: &str, upload: &str) -> String {
    let key = crate::hex(&crate::md5(key.as_bytes()));
    format!("{}{key}/{upload}", client.dialect().uploads)
}

/// The ID of the block of part `n` of `upload` with the MD5 `md5`: the
/// upload's 16 bytes, `n`'s 4 and the MD5's 16, base64, so every block of
/// every upload has an ID of one length, as Azure requires of a blob's.
fn block_id(upload: &[u8; 16], n: u32, md5: &[u8; 16]) -> String {
    let mut id = upload.to_vec();
    id.extend(n.to_be_bytes());
    id.extend(md5);
    STANDARD.encode(id)
}

/// The part number and the MD5 of a block of `upload` with the ID `id`;
/// `None` for another upload's.
fn part_of(upload: &[u8; 16], id: &str) -> Option<(u32, [u8; 16])> {
    let id = STANDARD.decode(id).ok()?;
    let (n, md5) = id.strip_prefix(upload)?.split_first_chunk::<4>()?;
    Some((u32::from_be_bytes(*n), md5.try_into().ok()?))
}

/// The header of `ETAG_METADATA`.
pub fn etag_header() -> String {
    format!("{}{ETAG_METADATA}", Azure::METADATA)
}

/// The refusal of `call` on `key` for an upload there is not.
fn no_upload(call: &str, key: &str) -> Error {
    crate::bucket::refused(format!("{call} {key}"), 404, "NoSuchUpload")
}

/// `call`'s refusal of the parts it was given.
fn bad_parts(call: &str, key: &str, code: &str) -> Error {
    crate::bucket::refused(format!("{call} {key}"), 400, code)
}

#[cfg(test)]
#[path = "azure_uploads-test.rs"]
mod tests;
