// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
// https://opensource.org/licenses/Apache-2.0

function expectType<T>(_value: T) {}

declare const aws: AwsCredentialBinding;
declare const gcp: GcpCredentialBinding;
declare const anthropic: AnthropicCredentialBinding;
declare const openai: OpenAiCredentialBinding;
declare const azure: AzureCredentialBinding;

// SDKs take a fetch with the global fetch's signature.
type SdkFetch = (
  input: RequestInfo | URL,
  init?: RequestInit
) => Promise<Response>;
expectType<SdkFetch>((input, init) => aws.fetch(input, init));
expectType<SdkFetch>((input, init) => gcp.fetch(input, init));
expectType<SdkFetch>((input, init) => anthropic.fetch(input, init));
expectType<SdkFetch>((input, init) => openai.fetch(input, init));
expectType<SdkFetch>((input, init) => azure.fetch(input, init));

// Each provider's binding is a FederatedCredentialBinding.
expectType<FederatedCredentialBinding[]>([aws, gcp, anthropic, openai, azure]);

// An AWS SDK v3 HttpRequest, as handle({ ...request }) passes it.
const sdkRequest = {
  method: 'POST',
  protocol: 'https:',
  hostname: 'sqs.us-east-1.amazonaws.com',
  path: '/',
  query: { Action: 'SendMessage', Attribute: ['a', 'b'], Flag: null },
  headers: { 'content-type': 'application/x-www-form-urlencoded' },
  body: new Uint8Array(),
};
expectType<Promise<{ response: AwsCredentialBindingResponse }>>(
  aws.handle({ ...sdkRequest })
);

async function readResponse() {
  const { response } = await aws.handle({ ...sdkRequest, port: 443 });
  expectType<number>(response.statusCode);
  expectType<Record<string, string>>(response.headers);
  expectType<ReadableStream | null>(response.body);
}

// @ts-expect-error `hostname` is required.
aws.handle({ method: 'GET', protocol: 'https:', path: '/', headers: {} });
// @ts-expect-error Only the AWS binding is an SDK request handler.
gcp.handle(sdkRequest);
// @ts-expect-error Only the AWS binding is an SDK request handler.
azure.handle(sdkRequest);
