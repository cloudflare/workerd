/**
 * A `federated_credentials` binding with `provider: "aws"`. It assumes the IAM
 * role set in its config and signs requests to AWS with the role's session.
 * The Worker never holds the session or the OIDC token it was exchanged for.
 *
 * A binding error, such as `aws_host_not_allowed`, is thrown as an `Error`
 * whose message starts with the code.
 */
interface AwsCredentialBinding {
  /**
   * Signs the request with SigV4, sends it to AWS, and returns AWS's
   * response. Only HTTPS requests to AWS hosts are signed, and never to STS.
   */
  fetch(input: RequestInfo | URL, init?: RequestInit): Promise<Response>;
  /**
   * An AWS SDK v3 request handler. Pass the SDK's request as a plain object:
   * `handle({ ...request })`.
   */
  handle(
    request: AwsCredentialBindingRequest,
  ): Promise<{ response: AwsCredentialBindingResponse }>;
}

/** The AWS SDK v3 `HttpRequest` that `AwsCredentialBinding.handle()` takes. */
interface AwsCredentialBindingRequest {
  method: string;
  protocol: string;
  hostname: string;
  port?: number;
  path: string;
  query?: Record<string, string | string[] | null>;
  headers: Record<string, string>;
  body?: string | Uint8Array | ReadableStream<Uint8Array> | null;
}

/** The AWS SDK v3 `HttpResponse` that `AwsCredentialBinding.handle()` returns. */
interface AwsCredentialBindingResponse {
  statusCode: number;
  headers: Record<string, string>;
  body: ReadableStream | null;
}

/**
 * A `federated_credentials` binding with `provider: "gcp"`. It sends requests
 * to Google APIs with a Google access token: the federated token, a service
 * account's, or a Workspace user's through domain-wide delegation. With
 * `target_url`, it instead sends requests to that private Cloud Run service
 * with the service account's ID token for it. The Worker never holds the
 * token or the OIDC token it was exchanged for.
 *
 * A binding error, such as `gcp_host_not_allowed`, is thrown as an `Error`
 * whose message starts with the code.
 */
interface GcpCredentialBinding {
  /**
   * Sends the request with the binding's token and returns the response
   * unchanged. Only HTTPS requests to `*.googleapis.com` are sent, or, with
   * `target_url`, only requests to that Cloud Run service URL.
   */
  fetch(input: RequestInfo | URL, init?: RequestInit): Promise<Response>;
}

/**
 * A `federated_credentials` binding with `provider: "anthropic"`. It sends
 * requests to the Claude API with an access token from the federation rule set
 * in its config. The Worker never holds the token or the OIDC token it was
 * exchanged for.
 *
 * A binding error, such as `anthropic_host_not_allowed`, is thrown as an
 * `Error` whose message starts with the code.
 */
interface AnthropicCredentialBinding {
  /**
   * Sends the request to `api.anthropic.com` with the binding's access token,
   * and returns the response. Pass it as the SDK's `fetch`:
   * `fetch: (input, init) => env.CLAUDE.fetch(input, init)`.
   */
  fetch(input: RequestInfo | URL, init?: RequestInit): Promise<Response>;
}

/**
 * A `federated_credentials` binding with `provider: "openai"`. It sends
 * requests to the OpenAI API with an access token for the service account set
 * in its config. The Worker never holds the token or the OIDC token it was
 * exchanged for.
 *
 * A binding error, such as `openai_host_not_allowed`, is thrown as an `Error`
 * whose message starts with the code.
 */
interface OpenAiCredentialBinding {
  /**
   * Sends the request to `api.openai.com` with the binding's access token, and
   * returns the response. Pass it as the SDK's `fetch`:
   * `fetch: (input, init) => env.OPENAI.fetch(input, init)`.
   */
  fetch(input: RequestInfo | URL, init?: RequestInit): Promise<Response>;
}
