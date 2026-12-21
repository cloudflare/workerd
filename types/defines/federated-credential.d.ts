/**
 * The `fetch()` that every `federated_credentials` binding offers. The Worker
 * never holds the binding's credential or the OIDC token it was exchanged for.
 *
 * A binding error is thrown as an `Error` whose message starts with the code,
 * which starts with the provider, such as `aws_host_not_allowed`.
 */
interface FederatedCredentialBinding {
  /**
   * Sends the request with the binding's credential and returns the response.
   * Only HTTPS requests to the hosts the binding allows are sent.
   */
  fetch(input: RequestInfo | URL, init?: RequestInit): Promise<Response>;
}

/**
 * A `federated_credentials` binding with `provider: "aws"`. It assumes the IAM
 * role set in its config: `fetch()` signs requests to AWS hosts with the
 * role's session (SigV4), never requests to STS, and `handle()` does the same
 * for the AWS SDK v3.
 */
interface AwsCredentialBinding extends FederatedCredentialBinding {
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
 * A `federated_credentials` binding with `provider: "gcp"`. Its `fetch()`
 * sends requests to `*.googleapis.com` with a Google access token: the
 * federated token, a service account's, or a Workspace user's through
 * domain-wide delegation. With `target_url`, it instead sends requests only to
 * that private Cloud Run service, with the service account's ID token for it.
 */
interface GcpCredentialBinding extends FederatedCredentialBinding {}

/**
 * A `federated_credentials` binding with `provider: "anthropic"`. Its
 * `fetch()` sends requests to `api.anthropic.com` with an access token from
 * the federation rule set in its config. Pass it as the SDK's `fetch`:
 * `fetch: (input, init) => env.CLAUDE.fetch(input, init)`.
 */
interface AnthropicCredentialBinding extends FederatedCredentialBinding {}

/**
 * A `federated_credentials` binding with `provider: "openai"`. Its `fetch()`
 * sends requests to `api.openai.com` with an access token for the service
 * account set in its config. Pass it as the SDK's `fetch`:
 * `fetch: (input, init) => env.OPENAI.fetch(input, init)`.
 */
interface OpenAiCredentialBinding extends FederatedCredentialBinding {}

/**
 * A `federated_credentials` binding with `provider: "azure"`. Its `fetch()`
 * sends requests to Azure APIs, such as Microsoft Graph, Azure Resource
 * Manager and Key Vault, with a Microsoft Entra access token for the app
 * registration set in its config, one token per resource. Graph requests that
 * would add credentials to an app are refused. For an Azure SDK, send the
 * SDK's requests through it from a custom `httpClient`.
 */
interface AzureCredentialBinding extends FederatedCredentialBinding {}
