#![allow(
    unsafe_code,
    reason = "holds a cxx bridge and wraps the C++ objects behind it"
)]

use std::marker::PhantomData;
use std::pin::Pin;

use futures::TryFutureExt;
use kj_rs::KjOwn;
use static_assertions::assert_eq_align;
use static_assertions::assert_eq_size;

use crate::OwnOrMut;
use crate::Result;
use crate::io::AsyncInputStream;
use crate::io::AsyncIoStream;

#[cxx::bridge(namespace = "kj::rust")]
#[expect(
    clippy::missing_safety_doc,
    reason = "bridge declarations of raw KJ FFI functions; their contracts are KJ's own"
)]
pub mod ffi {
    unsafe extern "C++" {
        include!("workerd/rust/kj/ffi.h");
    }

    /// Corresponds to `kj::HttpMethod::Known`.
    /// Values are automatically assigned by `cxx` because of extern declaration below.
    #[derive(Debug, PartialEq, Eq, Copy, Clone)]
    #[repr(u8)]
    enum HttpMethodId {
        GET,
        HEAD,
        POST,
        PUT,
        DELETE,
        PATCH,
        PURGE,
        OPTIONS,
        TRACE,
        COPY,
        LOCK,
        MKCOL,
        MOVE,
        PROPFIND,
        PROPPATCH,
        SEARCH,
        UNLOCK,
        ACL,
        REPORT,
        MKACTIVITY,
        CHECKOUT,
        MERGE,
        MSEARCH,
        NOTIFY,
        SUBSCRIBE,
        UNSUBSCRIBE,
        QUERY,
        BAN,
        CONNECT,
        OTHER,
    }
    unsafe extern "C++" {
        type HttpMethodId;
    }

    /// Corresponds to `kj::HttpMethod`: its `id` and, for `OTHER`, its name (empty otherwise).
    struct HttpMethod {
        id: HttpMethodId,
        other: String,
    }

    // --- HttpHeaderId
    // Opaque handle to a kj::HttpHeaderId, which identifies a header by numeric index in an
    // HttpHeaderTable. This supports both builtin headers and custom headers registered via
    // HttpHeaderTable::Builder::add(). Pass these by reference from C++ to Rust and back.

    unsafe extern "C++" {
        type HttpHeaderId;
    }

    // --- HttpHeaders
    // TODO(when needed): support HttpHeaderId creation from rust.

    /// Corresponds to `kj::HttpHeaders::BuiltinIndicesEnum`.
    /// Values are automatically assigned by `cxx` because of extern declaration below.
    #[derive(Debug, PartialEq, Eq, Copy, Clone)]
    #[repr(u32)]
    pub enum BuiltinIndicesEnum {
        CONNECTION,
        KEEP_ALIVE,
        TE,
        TRAILER,
        UPGRADE,
        CONTENT_LENGTH,
        TRANSFER_ENCODING,
        SEC_WEBSOCKET_KEY,
        SEC_WEBSOCKET_VERSION,
        SEC_WEBSOCKET_ACCEPT,
        SEC_WEBSOCKET_EXTENSIONS,
        HOST,
        DATE,
        LOCATION,
        CONTENT_TYPE,
        RANGE,
        CONTENT_RANGE,
    }

    unsafe extern "C++" {
        type BuiltinIndicesEnum;
        type HttpHeaderTable;
        type HttpHeaders;
        fn new_http_header_table() -> KjOwn<HttpHeaderTable>;
        /// # Safety
        ///
        /// The headers keep a reference to `table`, which the `KjOwn` does not carry: the caller
        /// keeps `table` alive for as long as they exist (`Headers::new` does).
        unsafe fn new_http_headers(table: &HttpHeaderTable) -> KjOwn<HttpHeaders>;
        /// # Safety
        ///
        /// The clone keeps references to the table of `this_` and to the names and values it
        /// holds, which the `KjOwn` does not carry: the caller keeps `this_` alive and unchanged
        /// for as long as the clone exists (`HeadersRef::clone_shallow` does).
        unsafe fn clone_shallow(this_: &HttpHeaders) -> KjOwn<HttpHeaders>;
        fn clear_headers(this_: Pin<&mut HttpHeaders>);
        fn set_header(this_: Pin<&mut HttpHeaders>, id: BuiltinIndicesEnum, value: &str);
        unsafe fn get_header<'a>(
            this_: &'a HttpHeaders,
            id: BuiltinIndicesEnum,
        ) -> KjMaybe<&'a [u8]>;
        unsafe fn get_header_by_id<'a>(
            this_: &'a HttpHeaders,
            id: &HttpHeaderId,
        ) -> KjMaybe<&'a [u8]>;
        unsafe fn get_header_by_name<'a>(this_: &'a HttpHeaders, name: &str) -> KjMaybe<&'a [u8]>;
    }

    // --- kj::HttpService ffi

    unsafe extern "C++" {
        type TlsStarterCallback;
    }

    /// Corresponds to `kj::HttpConnectSettings`.
    struct HttpConnectSettings<'a> {
        use_tls: bool,
        tls_starter: KjMaybe<Pin<&'a mut TlsStarterCallback>>,
    }

    unsafe extern "C++" {
        type AsyncInputStream = crate::io::ffi::AsyncInputStream;
        type AsyncIoStream = crate::io::ffi::AsyncIoStream;
        type AsyncOutputStream = crate::io::ffi::AsyncOutputStream;
        type ConnectResponse;
        type HttpServiceResponse;
        type HttpService;
        /// `kj::WebSocket`, driven from C++; Rust only carries it between kj interfaces.
        type WebSocket;

        fn response_send(
            this_: Pin<&mut HttpServiceResponse>,
            status_code: u32,
            status_text: &str,
            headers: &HttpHeaders,
            expected_body_size: KjMaybe<u64>,
        ) -> Result<KjOwn<AsyncOutputStream>>;

        fn response_accept_websocket(
            this_: Pin<&mut HttpServiceResponse>,
            headers: &HttpHeaders,
        ) -> Result<KjOwn<WebSocket>>;

        fn connect_response_accept(
            this_: Pin<&mut ConnectResponse>,
            status_code: u32,
            status_text: &str,
            headers: &HttpHeaders,
        ) -> Result<()>;

        fn connect_response_reject(
            this_: Pin<&mut ConnectResponse>,
            status_code: u32,
            status_text: &str,
            headers: &HttpHeaders,
            expected_body_size: KjMaybe<u64>,
        ) -> Result<KjOwn<AsyncOutputStream>>;

        /// The method named `name`. Fails for a name `kj::HttpMethod::parse()` refuses.
        fn parse_method(name: &[u8]) -> Result<HttpMethod>;

        /// Corresponds to `kj::HttpService::request`. Fails for an `OTHER` method whose name
        /// `kj::HttpMethod::parse()` refuses.
        async fn request(
            this_: Pin<&mut HttpService>,
            method: HttpMethod,
            url: &[u8],
            headers: &HttpHeaders,
            request_body: Pin<&mut AsyncInputStream>,
            response: Pin<&mut HttpServiceResponse>,
        ) -> Result<()>;

        /// Corresponds to `kj::HttpService::connect`.
        async fn connect(
            this_: Pin<&mut HttpService>,
            host: &[u8],
            headers: &HttpHeaders,
            connection: Pin<&mut AsyncIoStream>,
            response: Pin<&mut ConnectResponse>,
            settings: HttpConnectSettings<'_>,
        ) -> Result<()>;
    }

    // DynHttpService
    extern "Rust" {
        type DynHttpService;

        async unsafe fn request<'a>(
            self: &'a mut DynHttpService,
            method: HttpMethod,
            url: &'a [u8],
            headers: &'a HttpHeaders,
            request_body: Pin<&'a mut AsyncInputStream>,
            response: Pin<&'a mut HttpServiceResponse>,
        ) -> Result<()>;

        async unsafe fn connect<'a>(
            self: &'a mut DynHttpService,
            host: &'a [u8],
            headers: &'a HttpHeaders,
            connection: Pin<&'a mut AsyncIoStream>,
            response: Pin<&'a mut ConnectResponse>,
            settings: HttpConnectSettings<'a>,
        ) -> Result<()>;
    }

    impl Box<DynHttpService> {}
    impl KjOwn<ConnectResponse> {}
    impl KjOwn<HttpService> {}
    impl KjOwn<HttpServiceResponse> {}
    impl KjOwn<TlsStarterCallback> {}
}

assert_eq_size!(ffi::HttpConnectSettings, [u8; 16]);
assert_eq_align!(ffi::HttpConnectSettings, u64);

pub type HeaderId = ffi::BuiltinIndicesEnum;
pub type HeaderTable = ffi::HttpHeaderTable;

impl ffi::HttpHeaderTable {
    /// A table of kj's builtin headers only (`kj::HttpHeaderTable`'s default constructor).
    #[must_use]
    pub fn builtin() -> KjOwn<Self> {
        ffi::new_http_header_table()
    }
}
pub type CustomHeader = ffi::HttpHeaderId;

// TODO(tewaro) soon: replace by enum HeaderId

/// Non-owning reference to a `kj::HttpHeaderId`.
///
/// `CustomHeader` is an opaque CXX type representing `HttpHeaderId` and can only be passed by
/// reference across the FFI boundary. This wrapper makes the borrow lifetime explicit and provides
/// a safe Rust handle.
///
/// `repr(transparent)` guarantees the same layout as `&ffi::HttpHeaderId` (i.e. a single
/// pointer), which allows safe reinterpretation of `&[*const HttpHeaderId]` slices received
/// from C++ into `&[CustomHeaderId]` via [`CustomHeaderId::from_ptr_slice`].
#[derive(Clone, Copy)]
#[repr(transparent)]
pub struct CustomHeaderId<'a>(&'a CustomHeader);

impl<'a> From<&'a CustomHeader> for CustomHeaderId<'a> {
    fn from(value: &'a CustomHeader) -> Self {
        CustomHeaderId(value)
    }
}

impl<'a> CustomHeaderId<'a> {
    /// Reinterpret a slice of `*const CustomHeader` pointers (as received from C++ via CXX) into
    /// a slice of `HttpHeader`.
    ///
    /// This is the canonical way to receive a `kj::ArrayPtr<const kj::HttpHeaderId>` from C++:
    /// the C++ side converts the array into a `rust::Slice<const HttpHeaderId* const>` and the
    /// Rust side calls this function to get a safe `&[HttpHeaderIdRef]`.
    ///
    /// # Safety
    /// `CustomHeaderId` is `#[repr(transparent)]` over `&CustomHeader`, which has
    /// the same layout as `*const kj::HttpHeaderId`. The caller guarantees all pointers are valid.
    pub unsafe fn from_ptr_slice(ptrs: &'a [*const CustomHeader]) -> &'a [Self] {
        let ptr = std::ptr::from_ref::<[*const CustomHeader]>(ptrs) as *const [Self];
        // SAFETY: CustomHeaderId is #[repr(transparent)] over &CustomHeader; caller guarantees all pointers are valid.
        unsafe { &*ptr }
    }
}

/// Non-owning constant reference to `kj::HttpHeaders`
#[derive(Clone, Copy)]
pub struct HeadersRef<'a>(&'a ffi::HttpHeaders);

impl HeadersRef<'_> {
    pub fn get(&self, id: HeaderId) -> Option<&[u8]> {
        // SAFETY: self.0 is a valid HttpHeaders reference and id is a valid builtin header enum.
        unsafe { ffi::get_header(self.0, id).into() }
    }

    /// Look up a header by its `kj::HttpHeaderId`. This works for both builtin headers and custom
    /// headers registered via `HttpHeaderTable::Builder::add()`.
    pub fn get_by_id(&self, id: CustomHeaderId<'_>) -> Option<&[u8]> {
        // SAFETY: self.0 is a valid HttpHeaders reference and id.0 is a valid HttpHeaderId.
        unsafe { ffi::get_header_by_id(self.0, id.0).into() }
    }

    #[must_use]
    pub fn clone_shallow(&self) -> Headers<'_> {
        Headers {
            // SAFETY: the clone borrows `self`, and so the headers it refers to.
            own: unsafe { ffi::clone_shallow(self.0) },
            _marker: PhantomData,
        }
    }
}

impl<'a> HeadersRef<'a> {
    /// Look up a header value by name, matching case-insensitively.
    ///
    /// If the same header name appears more than once, the first set value is returned (matching
    /// [`get`](Self::get) / [`get_by_id`](Self::get_by_id)). Only headers that have been explicitly
    /// set are considered; a header registered in the header table but never set returns `None`.
    pub fn get_by_name(&self, name: &str) -> Option<&'a [u8]> {
        // SAFETY: the returned value borrows header storage owned for `'a`.
        unsafe { ffi::get_header_by_name(self.0, name).into() }
    }

    /// The underlying `kj::HttpHeaders`, for passing to FFI functions that take a `const&`.
    #[must_use]
    pub fn as_ffi(self) -> &'a ffi::HttpHeaders {
        self.0
    }
}

impl<'a> From<&'a ffi::HttpHeaders> for HeadersRef<'a> {
    fn from(value: &'a ffi::HttpHeaders) -> Self {
        HeadersRef(value)
    }
}

/// `HttpHeaders` that `kj::Own` the underlying C++ header object.
///
/// Notice, that despite the fact that headers are fully owned, because of a `shallowClone`
/// method, data might not be owned: hence the lifetime parameter.
pub struct Headers<'a> {
    own: KjOwn<ffi::HttpHeaders>,
    _marker: PhantomData<&'a ffi::HttpHeaders>,
}

impl<'a> Headers<'a> {
    #[must_use]
    pub fn new(table: &'a HeaderTable) -> Self {
        Self {
            // SAFETY: the headers borrow `table` for `'a`.
            own: unsafe { ffi::new_http_headers(table) },
            _marker: PhantomData,
        }
    }

    pub fn set(&mut self, id: HeaderId, value: &str) {
        ffi::set_header(self.own.as_mut(), id, value);
    }

    /// Remove all headers, leaving the collection empty. This is a destructive operation; after
    /// calling it, [`get`](HeadersRef::get) for any previously-set header returns `None`.
    pub fn clear(&mut self) {
        ffi::clear_headers(self.own.as_mut());
    }

    pub fn as_ref(&'a self) -> HeadersRef<'a> {
        HeadersRef(self.own.as_ref())
    }
}

impl<'a, 'b> From<&'b Headers<'a>> for HeadersRef<'b> {
    fn from(value: &'b Headers<'a>) -> Self {
        value.as_ref()
    }
}

/// A request method: one of those Rust code names, or any other, by name.
///
/// A method crosses the bridge as an [`ffi::HttpMethod`], its id and, for `OTHER`, its name, and
/// converts to and from this type with `From`. A method kj lists that has no variant here is an
/// `Other` too, by the name kj gives it.
#[derive(Debug, PartialEq, Eq, Clone)]
pub enum Method {
    GET,
    HEAD,
    POST,
    PUT,
    DELETE,
    PURGE,
    CONNECT,
    /// Any other method, by name.
    Other(String),
}

impl From<ffi::HttpMethod> for Method {
    fn from(method: ffi::HttpMethod) -> Self {
        match method.id {
            ffi::HttpMethodId::GET => Self::GET,
            ffi::HttpMethodId::HEAD => Self::HEAD,
            ffi::HttpMethodId::POST => Self::POST,
            ffi::HttpMethodId::PUT => Self::PUT,
            ffi::HttpMethodId::DELETE => Self::DELETE,
            ffi::HttpMethodId::PURGE => Self::PURGE,
            ffi::HttpMethodId::CONNECT => Self::CONNECT,
            ffi::HttpMethodId::OTHER => Self::Other(method.other),
            // A method kj lists that has no variant here. Its name is the name of its id.
            id => Self::Other(format!("{id:?}")),
        }
    }
}

impl From<Method> for ffi::HttpMethod {
    fn from(method: Method) -> Self {
        let (id, other) = match method {
            Method::GET => (ffi::HttpMethodId::GET, String::new()),
            Method::HEAD => (ffi::HttpMethodId::HEAD, String::new()),
            Method::POST => (ffi::HttpMethodId::POST, String::new()),
            Method::PUT => (ffi::HttpMethodId::PUT, String::new()),
            Method::DELETE => (ffi::HttpMethodId::DELETE, String::new()),
            Method::PURGE => (ffi::HttpMethodId::PURGE, String::new()),
            Method::CONNECT => (ffi::HttpMethodId::CONNECT, String::new()),
            Method::Other(name) => (ffi::HttpMethodId::OTHER, name),
        };
        Self { id, other }
    }
}

impl ffi::HttpMethod {
    /// The method named `name`, as kj reads it: the id of a method kj lists, or `OTHER` and the
    /// name. Fails for a name `kj::HttpMethod::parse()` refuses.
    pub fn parse(name: &[u8]) -> Result<Self> {
        Ok(ffi::parse_method(name)?)
    }
}

pub type ConnectSettings<'a> = ffi::HttpConnectSettings<'a>;

/// Non-owning mutable reference to `kj::HttpService::Response`.
pub struct ServiceResponse<'a>(Pin<&'a mut ffi::HttpServiceResponse>);

impl<'a> ServiceResponse<'a> {
    /// Send response metadata and obtain the writable response body stream.
    pub fn send<'h>(
        self,
        status_code: u32,
        status_text: &str,
        headers: impl Into<HeadersRef<'h>>,
        expected_body_size: Option<u64>,
    ) -> Result<crate::io::AsyncOutputStream<'a>> {
        Ok(ffi::response_send(
            self.0,
            status_code,
            status_text,
            headers.into().0,
            expected_body_size.into(),
        )?
        .into())
    }

    /// `kj::HttpService::Response::acceptWebSocket`: answer a WebSocket upgrade request with the
    /// server end of the WebSocket. Fails if the request was not a WebSocket upgrade.
    pub fn accept_websocket<'h>(
        self,
        headers: impl Into<HeadersRef<'h>>,
    ) -> Result<KjOwn<ffi::WebSocket>> {
        Ok(ffi::response_accept_websocket(self.0, headers.into().0)?)
    }

    pub fn into_ffi(self) -> Pin<&'a mut ffi::HttpServiceResponse> {
        self.0
    }
}

impl<'a> From<Pin<&'a mut ffi::HttpServiceResponse>> for ServiceResponse<'a> {
    fn from(value: Pin<&'a mut ffi::HttpServiceResponse>) -> Self {
        Self(value)
    }
}

/// Non-owning mutable reference to `kj::HttpService::ConnectResponse`.
pub struct ConnectResponse<'a>(Pin<&'a mut ffi::ConnectResponse>);

impl<'a> ConnectResponse<'a> {
    /// Accept the CONNECT request without a response body.
    pub fn accept<'h>(
        self,
        status_code: u32,
        status_text: &str,
        headers: impl Into<HeadersRef<'h>>,
    ) -> Result<()> {
        Ok(ffi::connect_response_accept(
            self.0,
            status_code,
            status_text,
            headers.into().0,
        )?)
    }

    /// Reject the CONNECT request and obtain the writable rejection body stream.
    pub fn reject<'h>(
        self,
        status_code: u32,
        status_text: &str,
        headers: impl Into<HeadersRef<'h>>,
        expected_body_size: Option<u64>,
    ) -> Result<crate::io::AsyncOutputStream<'a>> {
        Ok(ffi::connect_response_reject(
            self.0,
            status_code,
            status_text,
            headers.into().0,
            expected_body_size.into(),
        )?
        .into())
    }

    pub fn into_ffi(self) -> Pin<&'a mut ffi::ConnectResponse> {
        self.0
    }
}

impl<'a> From<Pin<&'a mut ffi::ConnectResponse>> for ConnectResponse<'a> {
    fn from(value: Pin<&'a mut ffi::ConnectResponse>) -> Self {
        Self(value)
    }
}

/// What a [`Service`] call ends with.
///
/// Its error is the `kj::Exception` itself, so an exception that passes through a service reaches
/// the caller with everything it holds: context, remote trace and stack trace included.
pub type ServiceResult = core::result::Result<(), cxx::KjException>;

#[async_trait::async_trait(?Send)]
pub trait Service {
    /// Make an HTTP request.
    async fn request<'a>(
        &'a mut self,
        method: Method,
        url: &'a [u8],
        headers: HeadersRef<'a>,
        request_body: Pin<&'a mut AsyncInputStream>,
        response: ServiceResponse<'a>,
    ) -> ServiceResult;

    /// Make a CONNECT request
    ///
    /// WARNING: as c++ implementation does, this method has an outbound _immediate_
    /// parameter inside `settings` (`tls_starter`).
    ///
    /// This method should be implement without using `async` method, since its body is called only
    /// when it is first polled, but by manually creating a future using async block.
    async fn connect<'a>(
        &'a mut self,
        host: &'a [u8],
        headers: HeadersRef<'a>,
        connection: Pin<&'a mut AsyncIoStream>,
        response: ConnectResponse<'a>,
        settings: ConnectSettings<'a>,
    ) -> ServiceResult;

    /// Boxes `self` for C++, which receives it as a `rust::Box<DynHttpService>` and calls its
    /// `request` and `connect` directly, as `kj/tests/ffi-test.c++` does. The box is not a
    /// `kj::HttpService`, and nothing adapts it into one.
    fn into_ffi(self) -> Box<DynHttpService>
    where
        Self: Sized + 'static,
    {
        Box::new(DynHttpService(Box::new(self)))
    }
}

pub struct CxxService<'a>(OwnOrMut<'a, ffi::HttpService>);

#[async_trait::async_trait(?Send)]
impl Service for CxxService<'_> {
    async fn request<'a>(
        &'a mut self,
        method: Method,
        url: &'a [u8],
        headers: HeadersRef<'a>,
        request_body: Pin<&'a mut AsyncInputStream>,
        response: ServiceResponse<'a>,
    ) -> ServiceResult {
        let service = self.0.as_mut();
        ffi::request(
            service,
            method.into(),
            url,
            headers.0,
            request_body,
            response.into_ffi(),
        )
        .await?;
        Ok(())
    }

    fn connect<'a, 'b>(
        &'a mut self,
        host: &'a [u8],
        headers: HeadersRef<'a>,
        connection: Pin<&'a mut AsyncIoStream>,
        response: ConnectResponse<'a>,
        settings: ConnectSettings<'a>,
    ) -> ::core::pin::Pin<Box<dyn ::core::future::Future<Output = ServiceResult> + 'b>>
    where
        'a: 'b,
        Self: 'b,
    {
        let service = self.0.as_mut();
        Box::pin(
            ffi::connect(
                service,
                host,
                headers.0,
                connection,
                response.into_ffi(),
                settings,
            )
            .map_err(Into::into),
        )
    }
}

impl From<KjOwn<ffi::HttpService>> for CxxService<'_> {
    fn from(value: KjOwn<ffi::HttpService>) -> Self {
        CxxService(value.into())
    }
}

pub struct DynHttpService(Box<dyn Service>);

impl DynHttpService {
    async fn request<'a>(
        &'a mut self,
        method: ffi::HttpMethod,
        url: &'a [u8],
        headers: &'a ffi::HttpHeaders,
        request_body: Pin<&'a mut AsyncInputStream>,
        response: Pin<&'a mut ffi::HttpServiceResponse>,
    ) -> ServiceResult {
        let method = Method::from(method);
        let response = ServiceResponse::from(response);
        self.0
            .request(method, url, HeadersRef(headers), request_body, response)
            .await?;
        Ok(())
    }

    fn connect<'a>(
        &'a mut self,
        host: &'a [u8],
        headers: &'a ffi::HttpHeaders,
        connection: Pin<&'a mut AsyncIoStream>,
        response: Pin<&'a mut ffi::ConnectResponse>,
        settings: ConnectSettings<'a>,
    ) -> impl Future<Output = ServiceResult> {
        let headers = HeadersRef(headers);
        let response = ConnectResponse::from(response);
        self.0
            .connect(host, headers, connection, response, settings)
    }
}
