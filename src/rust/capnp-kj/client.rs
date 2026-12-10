// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Calling a C++ capability from Rust.
//!
//! [`KjClient`] is the only `ClientHook` this crate creates. Promise resolution, embargoes,
//! pipelining and local calls are KJ's; these hooks forward to it.

use capnp::Error;
use capnp::any_pointer;
use capnp::capability::Promise;
use capnp::capability::RemotePromise;
use capnp::capability::Request;
use capnp::capability::Response;
use capnp::private::capability::ClientHook;
use capnp::private::capability::ParamsHook;
use capnp::private::capability::PipelineHook;
use capnp::private::capability::PipelineOp;
use capnp::private::capability::RequestHook;
use capnp::private::capability::ResponseHook;
use capnp::private::capability::ResultsHook;
use cxx::KjError;
use cxx::KjException;
use cxx::KjExceptionType;
use kj_rs::KjOwn;
use kj_rs::KjRc;

use crate::error::from_kj;
use crate::error::to_kj;
use crate::ffi::bridge;
use crate::message::CxxMessageReader;
use crate::message::RustMessage;

/// Identifies a [`KjClient`] among `ClientHook`s (`ClientHook::get_brand`), with the address of
/// the client, so that a hook that wraps a `KjClient` and forwards its brand doesn't pass for one.
/// It is not a secret: code that holds a `KjClient` can compute it for any address from the
/// client's brand and address, which are both public.
static KJ_BRAND: u8 = 0;

fn kj_brand(client: *const ()) -> usize {
    std::ptr::from_ref(&KJ_BRAND).addr() ^ client.addr()
}

/// A Rust `ClientHook` over a C++ capability.
pub struct KjClient {
    hook: KjOwn<bridge::ClientHook>,
}

impl KjClient {
    pub fn new(hook: KjOwn<bridge::ClientHook>) -> Self {
        Self { hook }
    }

    /// Returns the C++ capability behind `hook`.
    ///
    /// Every `ClientHook` that reaches this crate's messages is a `KjClient`, since this crate
    /// creates no other kind; a foreign one, such as a client from `capnp_rpc::new_client`,
    /// becomes a broken capability.
    ///
    /// The downcast trusts `get_brand()`, a safe trait method, so its soundness rests on an
    /// assumption: no `ClientHook` but a `KjClient` returns `kj_brand()` of its own address,
    /// except by forwarding the brand of a `KjClient` at the same address. capnp-rust's brands
    /// can't enforce that. A hook can compute `kj_brand()` of any address from a real
    /// `KjClient`'s brand and address, and return it for its own; a hook that did so on purpose
    /// would make this downcast unsound. No hook in this crate does. What the check does catch
    /// is the honest wrapper: one that forwards an inner `KjClient`'s brand returns the brand of
    /// that client's address, which is its own only if the `KjClient` is its first field, and
    /// then it passes only if it also has `KjClient`'s size and alignment, so that its
    /// `KjClient` is all of it.
    pub fn into_kj(hook: Box<dyn ClientHook>) -> KjOwn<bridge::ClientHook> {
        let address = std::ptr::from_ref::<dyn ClientHook>(&*hook).cast::<()>();
        if hook.get_brand() != kj_brand(address)
            || std::mem::size_of_val(&*hook) != std::mem::size_of::<Self>()
            || std::mem::align_of_val(&*hook) != std::mem::align_of::<Self>()
        {
            return bridge::new_broken_cap(KjException::from(KjError::new(
                KjExceptionType::Failed,
                "capnp-kj: capability is not backed by KJ; make Rust servers' clients with \
                 capnp_kj::new_client, not capnp_rpc::new_client"
                    .to_owned(),
            )));
        }
        #[expect(
            clippy::cast_ptr_alignment,
            reason = "the hook has KjClient's alignment, checked above"
        )]
        let raw = Box::into_raw(hook).cast::<Self>();
        #[expect(
            unsafe_code,
            reason = "downcasting a trait object identified by its brand"
        )]
        // Safety: assuming, as above, that no hook forges another address's brand, only a
        // `KjClient` at `address` returns `kj_brand(address)` from `get_brand()`, or a hook whose
        // first field is that `KjClient` and that forwards its brand. The box's value has
        // `KjClient`'s size and alignment, so it is either a `KjClient` or a hook whose bytes are
        // exactly its `KjClient`'s, and `Box::from_raw` frees the allocation with the layout it
        // was made with. A wrapping hook's own `Drop` doesn't run, which leaks at most what it
        // owns besides the `KjClient`.
        let client = unsafe { Box::from_raw(raw) };
        client.hook
    }

    fn add_ref_kj(&self) -> KjOwn<bridge::ClientHook> {
        bridge::client_add_ref(&self.hook)
    }
}

impl ClientHook for KjClient {
    fn add_ref(&self) -> Box<dyn ClientHook> {
        Box::new(Self::new(self.add_ref_kj()))
    }

    fn new_call(
        &self,
        interface_id: u64,
        method_id: u16,
        size_hint: Option<capnp::MessageSize>,
    ) -> Request<any_pointer::Owned, any_pointer::Owned> {
        Request::new(Box::new(KjRequest::new(
            self.add_ref_kj(),
            interface_id,
            method_id,
            size_hint,
        )))
    }

    fn call(
        &self,
        interface_id: u64,
        method_id: u16,
        params: Box<dyn ParamsHook>,
        mut results: Box<dyn ResultsHook>,
    ) -> Promise<(), Error> {
        let mut request = KjRequest::new(self.add_ref_kj(), interface_id, method_id, None);
        if let Err(e) = params.get().and_then(|p| request.get().set_as(p)) {
            return Promise::err(e);
        }
        drop(params);
        let remote = Box::new(request).send();
        Promise::from_future(async move {
            let response = remote.promise.await?;
            results.get()?.set_as(response.get()?)?;
            Ok(())
        })
    }

    fn get_brand(&self) -> usize {
        kj_brand(std::ptr::from_ref(self).cast())
    }

    fn get_ptr(&self) -> usize {
        bridge::client_ptr(&self.hook)
    }

    fn get_resolved(&self) -> Option<Box<dyn ClientHook>> {
        Option::<KjOwn<bridge::ClientHook>>::from(bridge::client_get_resolved(&self.hook))
            .map(|hook| Box::new(Self::new(hook)) as Box<dyn ClientHook>)
    }

    fn when_more_resolved(&self) -> Option<Promise<Box<dyn ClientHook>, Error>> {
        let resolve = match bridge::client_when_more_resolved(&self.hook) {
            Ok(maybe) => Option::<KjOwn<bridge::CxxResolve>>::from(maybe)?,
            Err(e) => return Some(Promise::err(from_kj(&e))),
        };
        let future = bridge::resolve_wait(resolve);
        Some(Promise::from_future(async move {
            let resolved = future.await.map_err(|e| from_kj(&e))?;
            Ok(Box::new(Self::new(resolved)) as Box<dyn ClientHook>)
        }))
    }

    fn when_resolved(&self) -> Promise<(), Error> {
        let hook = self.add_ref_kj();
        Promise::from_future(async move {
            bridge::client_when_resolved(hook)
                .await
                .map_err(|e| from_kj(&e))
        })
    }
}

/// A call being built in Rust, to a C++ capability.
struct KjRequest {
    client: KjOwn<bridge::ClientHook>,
    interface_id: u64,
    method_id: u16,
    params: RustMessage,
}

impl KjRequest {
    fn new(
        client: KjOwn<bridge::ClientHook>,
        interface_id: u64,
        method_id: u16,
        size_hint: Option<capnp::MessageSize>,
    ) -> Self {
        Self {
            client,
            interface_id,
            method_id,
            params: RustMessage::new(size_hint),
        }
    }
}

impl RequestHook for KjRequest {
    fn get(&mut self) -> any_pointer::Builder<'_> {
        match self.params.root() {
            Ok(root) => root,
            // `new` initialized the root, and an `AnyPointer` root reads as any pointer.
            Err(_) => unreachable!(),
        }
    }

    fn get_brand(&self) -> usize {
        0
    }

    fn send(self: Box<Self>) -> RemotePromise<any_pointer::Owned> {
        let Self {
            client,
            interface_id,
            method_id,
            params,
        } = *self;
        match bridge::client_send(&client, interface_id, method_id, &params) {
            Ok(call) => {
                let pipeline: Box<dyn PipelineHook> = match Option::from(call.pipeline) {
                    Some(hook) => Box::new(KjPipeline { hook }),
                    None => Box::new(broken_pipeline(Error::failed(
                        "call did not return a pipeline".to_owned(),
                    ))),
                };
                let response = bridge::call_response(call.call);
                RemotePromise {
                    promise: Promise::from_future(async move {
                        let message = response.await.map_err(|e| from_kj(&e))?;
                        Ok(Response::new(Box::new(KjResponse {
                            message: CxxMessageReader::new(message),
                        })
                            as Box<dyn ResponseHook>))
                    }),
                    pipeline: any_pointer::Pipeline::new(pipeline),
                }
            }
            Err(e) => RemotePromise {
                promise: Promise::err(from_kj(&e)),
                pipeline: any_pointer::Pipeline::new(Box::new(BrokenPipeline { exception: e })),
            },
        }
    }

    fn send_streaming(self: Box<Self>) -> Promise<(), Error> {
        let Self {
            client,
            interface_id,
            method_id,
            params,
        } = *self;
        // Sent now rather than when the promise is first polled, so that streaming calls reach
        // the server in the order they were sent, as `send()`'s do.
        let sent = bridge::client_send_streaming(client, interface_id, method_id, Box::new(params));
        Promise::from_future(async move { sent.await.map_err(|e| from_kj(&e)) })
    }

    fn tail_send(self: Box<Self>) -> Option<(u32, Promise<(), Error>, Box<dyn PipelineHook>)> {
        // Only the two-party RPC system can turn a call into a tail call.
        None
    }
}

/// The response to a call from Rust: a copy of the results, read in place.
struct KjResponse {
    message: CxxMessageReader,
}

impl ResponseHook for KjResponse {
    fn get(&self) -> capnp::Result<any_pointer::Reader<'_>> {
        self.message.root()
    }
}

/// The pipeline of a call from Rust to C++.
struct KjPipeline {
    hook: KjRc<bridge::PipelineHook>,
}

impl PipelineHook for KjPipeline {
    fn add_ref(&self) -> Box<dyn PipelineHook> {
        Box::new(Self {
            hook: self.hook.clone(),
        })
    }

    fn get_pipelined_cap(&self, ops: &[PipelineOp]) -> Box<dyn ClientHook> {
        let pointer_indices: Vec<u16> = ops
            .iter()
            .filter_map(|op| match op {
                PipelineOp::Noop => None,
                PipelineOp::GetPointerField(index) => Some(*index),
            })
            .collect();
        // As capnp-rust's own pipelines do, a path that doesn't lead to a capability gives a
        // broken one, whose calls fail with the reason.
        let hook = match bridge::pipeline_get_cap(&self.hook, &pointer_indices) {
            Ok(hook) => hook,
            Err(e) => bridge::new_broken_cap(e),
        };
        Box::new(KjClient::new(hook))
    }
}

/// The pipeline of a call that failed before it was sent: its capabilities' calls fail with the
/// call's exception, of the same type and with the same details.
pub struct BrokenPipeline {
    exception: KjException,
}

pub fn broken_pipeline(error: Error) -> BrokenPipeline {
    BrokenPipeline {
        exception: KjException::from(to_kj(error)),
    }
}

impl PipelineHook for BrokenPipeline {
    fn add_ref(&self) -> Box<dyn PipelineHook> {
        Box::new(Self {
            exception: self.exception.clone(),
        })
    }

    fn get_pipelined_cap(&self, _ops: &[PipelineOp]) -> Box<dyn ClientHook> {
        Box::new(KjClient::new(bridge::new_broken_cap(
            self.exception.clone(),
        )))
    }
}
