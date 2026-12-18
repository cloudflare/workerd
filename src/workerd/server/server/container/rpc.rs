// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! `rpc::Container` and the capabilities it hands out, served through capnp-kj: a container's
//! client, the processes it starts and its ports.
//!
//! A `ByteStream` stays the KJ stream the C++ worker factory's `capnp::ByteStreamFactory` makes
//! of it. The Worker's side uses the same factory, which finds the stream behind the capability
//! and writes to it without an RPC call per write.

use std::pin::pin;
use std::rc::Rc;

use byte_stream_capnp::byte_stream;
use container_capnp::container;
use container_capnp::container::port;
use container_capnp::container::process_handle;
use cxx::KjExceptionType;
use futures::FutureExt;
use futures::channel::oneshot;
use futures::future::Either;
use futures::future::Shared;
use futures::future::select;

use super::client::ContainerClient;
use super::client::Source;
use super::client::StartParams;
use super::egress::Protocol;
use super::exec::ExecParams;
use super::exec::Output;
use super::exec::Process;
use super::port::Port;
use super::port::tunnel;
use crate::bridge::ffi;
use crate::config::Factory;

/// `container.capnp` and `byte-stream.capnp` are `$Cxx.allowCancellation`, so these servers are
/// too.
fn new_client<C, S>(server: S) -> C
where
    C: capnp::capability::FromServer<S> + capnp::traits::HasTypeId,
{
    capnp_kj::new_client(server, capnp_kj::Cancellation::Allow)
}

/// The error a capability returns for a failed call of the client.
fn rpc_error(error: crate::Error) -> capnp::Error {
    capnp_kj::from_kj(&cxx::KjException::from(error))
}

fn text(text: capnp::text::Reader<'_>) -> capnp::Result<String> {
    Ok(text.to_str()?.to_owned())
}

fn texts(list: capnp::text_list::Reader<'_>) -> capnp::Result<Vec<String>> {
    list.iter().map(|item| text(item?)).collect()
}

fn labels(
    list: capnp::struct_list::Reader<'_, container::label::Owned>,
) -> capnp::Result<Vec<(String, String)>> {
    list.iter()
        .map(|label| Ok((text(label.get_name()?)?, text(label.get_value()?)?)))
        .collect()
}

/// `rpc::Container`: a container's client.
pub struct ContainerServer {
    client: Rc<ContainerClient>,
}

impl ContainerServer {
    /// The client as the capability an actor holds.
    pub fn new_client(client: Rc<ContainerClient>) -> container::Client {
        new_client(Self { client })
    }

    fn factory(&self) -> &Rc<Factory> {
        self.client.factory()
    }

    /// A Worker's `ByteStream` a process's output goes to.
    fn output(&self, stream: byte_stream::Client) -> Output {
        ffi::factory_byte_stream_output(self.factory().raw(), capnp_kj::client_into_kj(stream))
    }

    async fn set_egress(
        &self,
        protocol: Protocol,
        host_port: capnp::text::Reader<'_>,
        token: capnp::data::Reader<'_>,
    ) -> capnp::Result<()> {
        let host_port = host_port.to_str()?;
        self.client
            .set_egress(protocol, host_port, token)
            .await
            .map_err(rpc_error)
    }
}

impl container::Server for ContainerServer {
    async fn status(
        self: Rc<Self>,
        _params: container::StatusParams,
        mut results: container::StatusResults,
    ) -> capnp::Result<()> {
        let running = self.client.status().await.map_err(rpc_error)?;
        results.get().set_running(running);
        Ok(())
    }

    async fn start(
        self: Rc<Self>,
        params: container::StartParams,
        _results: container::StartResults,
    ) -> capnp::Result<()> {
        let params = params.get()?;
        let source = params.get_source();
        // A source this build does not know falls back to the configured image.
        let source = match source.which() {
            Ok(container::start_params::source::Image(image)) => Source::Image(text(image?)?),
            Ok(container::start_params::source::ContainerSnapshotId(id))
                if source.has_container_snapshot_id() =>
            {
                Source::ContainerSnapshot(text(id?)?)
            }
            _ => Source::Default,
        };
        let entrypoint = if params.has_entrypoint() {
            Some(texts(params.get_entrypoint()?)?)
        } else {
            None
        };
        let environment = if params.has_environment_variables() {
            Some(texts(params.get_environment_variables()?)?)
        } else {
            None
        };
        let directory_snapshots = params
            .get_directory_snapshots()?
            .iter()
            .map(|snapshot| {
                Ok((
                    text(snapshot.get_snapshot_id()?)?,
                    text(snapshot.get_restore_path()?)?,
                ))
            })
            .collect::<capnp::Result<_>>()?;
        let start = StartParams {
            entrypoint,
            environment,
            enable_internet: params.get_enable_internet(),
            labels: labels(params.get_labels()?)?,
            directory_snapshots,
            source,
            pid_namespace: params
                .get_compatibility_flags()?
                .get_containers_pid_namespace(),
        };
        self.client.start(start).await.map_err(rpc_error)
    }

    async fn monitor(
        self: Rc<Self>,
        _params: container::MonitorParams,
        mut results: container::MonitorResults,
    ) -> capnp::Result<()> {
        let exit_code = self.client.monitor().await.map_err(rpc_error)?;
        results.get().set_exit_code(exit_code);
        Ok(())
    }

    async fn destroy(
        self: Rc<Self>,
        _params: container::DestroyParams,
        _results: container::DestroyResults,
    ) -> capnp::Result<()> {
        self.client.destroy().await.map_err(rpc_error)
    }

    async fn signal(
        self: Rc<Self>,
        params: container::SignalParams,
        _results: container::SignalResults,
    ) -> capnp::Result<()> {
        let signo = params.get()?.get_signo();
        self.client.signal(signo).await.map_err(rpc_error)
    }

    async fn get_tcp_port(
        self: Rc<Self>,
        params: container::GetTcpPortParams,
        mut results: container::GetTcpPortResults,
    ) -> capnp::Result<()> {
        let port = params.get()?.get_port();
        let port = self.client.tcp_port(port).await.map_err(rpc_error)?;
        results
            .get()
            .set_port(PortServer::new_client(Rc::clone(self.factory()), port));
        Ok(())
    }

    #[expect(
        clippy::unused_async_trait_impl,
        reason = "fails at once, as an async method of the generated Server trait"
    )]
    async fn listen_tcp(
        self: Rc<Self>,
        _params: container::ListenTcpParams,
        _results: container::ListenTcpResults,
    ) -> capnp::Result<()> {
        Err(capnp::Error::unimplemented(
            "listenTcp not implemented for Docker containers - use port mapping instead".to_owned(),
        ))
    }

    async fn set_inactivity_timeout(
        self: Rc<Self>,
        params: container::SetInactivityTimeoutParams,
        _results: container::SetInactivityTimeoutResults,
    ) -> capnp::Result<()> {
        let duration_ms = params.get()?.get_duration_ms();
        self.client
            .set_inactivity_timeout(duration_ms)
            .await
            .map_err(rpc_error)
    }

    async fn set_egress_http(
        self: Rc<Self>,
        params: container::SetEgressHttpParams,
        _results: container::SetEgressHttpResults,
    ) -> capnp::Result<()> {
        let params = params.get()?;
        self.set_egress(
            Protocol::Http,
            params.get_host_port()?,
            params.get_channel_token()?,
        )
        .await
    }

    async fn set_egress_https(
        self: Rc<Self>,
        params: container::SetEgressHttpsParams,
        _results: container::SetEgressHttpsResults,
    ) -> capnp::Result<()> {
        let params = params.get()?;
        self.set_egress(
            Protocol::Https,
            params.get_host_port()?,
            params.get_channel_token()?,
        )
        .await
    }

    async fn set_egress_tcp(
        self: Rc<Self>,
        params: container::SetEgressTcpParams,
        _results: container::SetEgressTcpResults,
    ) -> capnp::Result<()> {
        let params = params.get()?;
        self.set_egress(
            Protocol::Tcp,
            params.get_host_port()?,
            params.get_channel_token()?,
        )
        .await
    }

    async fn snapshot_directory(
        self: Rc<Self>,
        params: container::SnapshotDirectoryParams,
        mut results: container::SnapshotDirectoryResults,
    ) -> capnp::Result<()> {
        let params = params.get()?;
        let dir = params.get_dir()?.to_str()?;
        let snapshot = self
            .client
            .snapshot_directory(dir)
            .await
            .map_err(rpc_error)?;
        let mut result = results.get().init_snapshot();
        result.set_id(snapshot.id.as_str());
        result.set_size(snapshot.size);
        result.set_dir(snapshot.dir.as_str());
        if params.has_name() && !params.get_name()?.is_empty() {
            result.set_name(params.get_name()?);
        }
        Ok(())
    }

    async fn snapshot_container(
        self: Rc<Self>,
        params: container::SnapshotContainerParams,
        mut results: container::SnapshotContainerResults,
    ) -> capnp::Result<()> {
        let params = params.get()?;
        let snapshot = self.client.snapshot_container().await.map_err(rpc_error)?;
        let mut result = results.get().init_snapshot();
        result.set_id(snapshot.id.as_str());
        result.set_size(snapshot.size);
        if params.has_name() && !params.get_name()?.is_empty() {
            result.set_name(params.get_name()?);
        }
        Ok(())
    }

    async fn exec(
        self: Rc<Self>,
        params: container::ExecParams,
        mut results: container::ExecResults,
    ) -> capnp::Result<()> {
        let request = params.get()?;
        let options = request.get_params()?;
        let env = if options.has_env() {
            Some(texts(options.get_env()?)?)
        } else {
            None
        };
        let working_directory = if options.has_working_directory() {
            Some(text(options.get_working_directory()?)?)
        } else {
            None
        };
        let user = if options.has_user() {
            Some(text(options.get_user()?)?)
        } else {
            None
        };
        let pty = if options.has_pty() {
            let pty = options.get_pty()?;
            Some((pty.get_cols(), pty.get_rows()))
        } else {
            None
        };
        let exec = ExecParams {
            cmd: texts(request.get_cmd()?)?,
            env,
            working_directory,
            user,
            combined_output: options.get_combined_output(),
            pty,
        };
        let out = if request.has_stdout_writer() {
            Some(self.output(request.get_stdout_writer()?))
        } else {
            None
        };
        let err = if request.has_stderr_writer() {
            Some(self.output(request.get_stderr_writer()?))
        } else {
            None
        };
        let process = self.client.exec(exec, out, err).await.map_err(rpc_error)?;
        let mut result = results.get().init_process();
        result.set_pid(process.pid());
        result.set_handle(ProcessServer::new_client(
            Rc::clone(self.factory()),
            process,
        ));
        Ok(())
    }

    async fn inspect(
        self: Rc<Self>,
        _params: container::InspectParams,
        mut results: container::InspectResults,
    ) -> capnp::Result<()> {
        let inspected = self.client.inspect().await.map_err(rpc_error)?;
        let mut info = results.get().init_info();
        let Some(inspected) = inspected else {
            info.set_none(());
            return Ok(());
        };
        let mut started = info.init_started();
        let len = u32::try_from(inspected.labels.len())
            .map_err(|_| capnp::Error::failed("too many labels".to_owned()))?;
        let mut list = started.reborrow().init_labels(len);
        for (i, (name, value)) in (0..len).zip(&inspected.labels) {
            let mut label = list.reborrow().get(i);
            label.set_name(name.as_str());
            label.set_value(value.as_str());
        }
        started.set_image(inspected.image.as_str());
        Ok(())
    }

    async fn set_labels(
        self: Rc<Self>,
        params: container::SetLabelsParams,
        _results: container::SetLabelsResults,
    ) -> capnp::Result<()> {
        let labels = labels(params.get()?.get_labels()?)?;
        self.client.set_labels(labels).await.map_err(rpc_error)
    }
}

/// `rpc::Container::ProcessHandle`: a process `exec()` started.
pub struct ProcessServer {
    factory: Rc<Factory>,
    process: Process,
}

impl ProcessServer {
    /// The process as a capability.
    pub fn new_client(factory: Rc<Factory>, process: Process) -> process_handle::Client {
        new_client(Self { factory, process })
    }
}

impl process_handle::Server for ProcessServer {
    async fn wait(
        self: Rc<Self>,
        _params: process_handle::WaitParams,
        mut results: process_handle::WaitResults,
    ) -> capnp::Result<()> {
        let exit_code = self.process.wait().await.map_err(rpc_error)?;
        results.get().set_exit_code(exit_code);
        Ok(())
    }

    #[expect(
        clippy::unused_async_trait_impl,
        reason = "answers at once, as an async method of the generated Server trait"
    )]
    async fn stdin_writer(
        self: Rc<Self>,
        _params: process_handle::StdinWriterParams,
        mut results: process_handle::StdinWriterResults,
    ) -> capnp::Result<()> {
        let stdin = self.process.stdin_writer().map_err(rpc_error)?;
        let writer = ffi::factory_byte_stream(self.factory.raw(), stdin);
        results.get().set_writer(capnp_kj::client_from_kj(writer));
        Ok(())
    }

    async fn kill(
        self: Rc<Self>,
        params: process_handle::KillParams,
        _results: process_handle::KillResults,
    ) -> capnp::Result<()> {
        let signo = params.get()?.get_signo();
        self.process.kill(signo).await.map_err(rpc_error)
    }

    async fn resize(
        self: Rc<Self>,
        params: process_handle::ResizeParams,
        _results: process_handle::ResizeResults,
    ) -> capnp::Result<()> {
        let params = params.get()?;
        let (cols, rows) = (params.get_cols(), params.get_rows());
        self.process.resize(cols, rows).await.map_err(rpc_error)
    }
}

/// `rpc::Container::Port`: a port of the container, whose `connect()` is a tunnel to it.
pub struct PortServer {
    factory: Rc<Factory>,
    port: Port,
    /// Resolves once the port is dropped, which ends its tunnels' pumps.
    dropped: Shared<oneshot::Receiver<()>>,
    /// Resolves `dropped` when dropped.
    _dropping: oneshot::Sender<()>,
}

impl PortServer {
    /// The port as a capability.
    pub fn new_client(factory: Rc<Factory>, port: Port) -> port::Client {
        let (dropping, dropped) = oneshot::channel();
        new_client(Self {
            factory,
            port,
            dropped: dropped.shared(),
            _dropping: dropping,
        })
    }
}

impl port::Server for PortServer {
    async fn connect(
        self: Rc<Self>,
        params: port::ConnectParams,
        mut results: port::ConnectResults,
    ) -> capnp::Result<()> {
        let connection = self.port.connect().await.map_err(rpc_error)?;
        let down = capnp_kj::client_into_kj(params.get()?.get_down()?);
        let down = ffi::factory_byte_stream_output(self.factory.raw(), down);
        let (up, pump) = tunnel(connection, down);
        let up = ffi::factory_byte_stream(self.factory.raw(), up);
        results.get().set_up(capnp_kj::client_from_kj(up));
        // The pump runs as long as the port; once it is gone, so is the pump. The tunnel's peer
        // learns of a disconnect through the streams; only unexpected failures are logged.
        let dropped = self.dropped.clone();
        self.factory.spawn_detached(async move {
            let Either::Left((Err(e), _)) = select(pin!(pump), dropped).await else {
                return;
            };
            if !matches!(
                e.exception_type(),
                KjExceptionType::Disconnected | KjExceptionType::Overloaded
            ) {
                tracing::error!("container tunnel pump task failed: {}", e.description());
            }
        });
        Ok(())
    }
}
