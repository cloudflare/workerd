# Security

**workerd is not a hardened sandbox.** workerd isolates each Worker so that
it can reach only its configured resources. But it does not have enough
defense in depth against its own bugs. To run untrusted code, run workerd
in a virtual machine or another secure sandbox. The Cloudflare Workers
hosting service
[uses many more layers of defense in depth](https://blog.cloudflare.com/mitigating-spectre-and-other-security-threats-the-cloudflare-workers-security-model/).

## Report a vulnerability

Report a vulnerability through the Cloudflare
[bug bounty program](https://hackerone.com/cloudflare?type=team). For the
other channels, see
[SECURITY.md](https://github.com/cloudflare/workerd/blob/main/SECURITY.md)
in the repository.

## Security boundary

One cluster is one trust domain. workerd trusts the application code, the
instances, and the operators. Do not put tenants that do not trust each
other in one cluster.

A cluster also depends on two external boundaries: the
[private network](#protect-the-cluster-port) and the
[bucket credentials](#protect-the-bucket).

## Separate the listeners

A cluster instance opens two listeners.

| Listener | Serves | Required protection |
| --- | --- | --- |
| HTTP (default `localhost:8787`) | The Worker | Terminate TLS and authenticate users in a proxy or the application. |
| Cluster (`--cluster-addr`) | Traffic between instances | Allow access only from cluster instances. Never expose it to the public internet. |

By default, the HTTP listener serves plain HTTP. A
`config.capnp` can configure TLS on a socket.

The HTTP listener reserves no path, so the Worker gets every path. The
readiness check, `GET /ready`, is on the cluster port and needs no key.

## Protect the cluster port

The cluster port gives a holder of the cluster key full access to every
service in the instance. The key also signs the channel tokens that pass
service and Durable Object stubs over RPC.

Each connection between instances starts with a header that contains a MAC.
The MAC uses the cluster key. It covers the ID of the target instance, the
target address, a timestamp, and a nonce. Thus nobody can replay a
captured header, and no other instance accepts it. The MAC does not
identify the sender: any holder of the key can connect. The instances'
clocks must agree within 30 seconds.

The MAC authenticates only the connection. It does not encrypt or
authenticate the messages in it, so use a
[private network](cluster.md#the-network).

workerd refuses a public IP address as the cluster address or the
advertised address. Only `unsafePublicAddress` in the `cluster` block of a
`config.capnp` allows one, and a project configuration cannot set it.
workerd accepts these addresses:

- Private, loopback, and link-local addresses.
- Shared addresses (`100.64.0.0/10`), which Tailscale uses.
- Wildcards and hostnames.

A wildcard such as `0.0.0.0` listens on every interface, so put a firewall
on the port. workerd cannot check a hostname or a translated port, so make
sure that the advertised address routes to the cluster port.

## Protect the cluster key

The cluster key is at least 32 random bytes, for example the output of
`openssl rand -hex 32`. workerd does not store the key in the bucket. Pass
it from a secret store, not from the command history. To change the key,
stop every instance, then start them all with the new key. There is no
rolling change.

## Protect the bucket

The bucket credentials control the cluster. The bucket holds:

- The frames and snapshots of each object.
- The leader records, the instance leases, and the alarm index.
- The data of services such as R2.
- The Workers that `workerd deploy` publishes.

A holder of the bucket credentials can read and change every object. The
holder can also publish a Worker that every instance runs at its next
start, with that instance's access.

Give each credential access to one cluster's bucket or prefix only. An
Azure Shared Key gives access to every container in its storage account.
On Azure, use AKS Workload Identity with a role on the container, or give
each cluster its own storage account. Rotate a
credential after a possible disclosure. Use short-lived credentials where
you can. On Compute Engine and GKE, workerd gets them from the metadata
server. On EKS with a Pod Identity association, and on ECS with a task role,
workerd gets them from the container credentials endpoint. workerd replaces
them before they expire. It also replaces keys from the container
credentials endpoint when the bucket refuses them. It does not use IAM roles for
service accounts (IRSA) or EC2 instance profiles. On AKS, workerd gets
Microsoft Entra ID tokens through AKS Workload Identity, and replaces them
before they expire. It does not use the managed identity of a VM. For an
`s3://` bucket on other platforms, use `AWS_CREDENTIALS_FILE` to rotate
short-lived credentials without a restart. For an `az://` bucket outside
AKS, workerd uses the key in `AZURE_STORAGE_KEY`. It reads the key at
startup, so a new key applies at the next start.

## Set the forwarded-header policy

The `Host` header sets the hostname in `request.url`, and the client
controls it. Do not use an unchecked hostname for an authorization
decision. Check it against a list in the Worker, or put a trusted proxy in
front that replaces the header.

By default, workerd ignores `X-Forwarded-Proto`. In a `config.capnp`, set
`forwardedProtoHeader` in a socket's `http` options only when a trusted
proxy replaces that header.

## Send outbound requests through a proxy

If your network requires a forward proxy, set the proxy variables before
starting workerd. Worker code can keep using `fetch()`.

```sh
HTTP_PROXY=http://proxy.example.com:8080 \
HTTPS_PROXY=http://proxy.example.com:8080 \
NO_PROXY=example.org,api.example.net:443 \
workerd serve wrangler.jsonc
```

`HTTP_PROXY` and `HTTPS_PROXY` accept HTTP proxy URLs without credentials.
For HTTP, workerd sends the full URL to the proxy and strips any
`Proxy-Authorization` and `Proxy-Connection` headers set by the Worker.
For HTTPS and WebSockets, workerd opens a CONNECT tunnel, then negotiates
TLS with the destination for HTTPS and secure WebSockets. The proxy has
30 seconds to accept the connection and respond to CONNECT. If the proxy
is unreachable or refuses CONNECT, `fetch()` fails. workerd never retries
directly.

**Use a trusted proxy that restricts destination addresses.** The proxy
resolves hostnames, so workerd cannot check the addresses it resolves.
workerd still checks literal IP addresses and direct connections against
the default public address filter.

`NO_PROXY` lists domains, IP addresses and CIDR ranges separated by commas.
A domain includes its subdomains. Use `*.example.com` for subdomains only.
Add a port to a domain or IP address to match only that port. CIDR ranges
match literal IP addresses. Use `*` to go direct for all destinations.
Lowercase variables also work. Nonempty uppercase values take precedence.

These settings apply to the default `internet` service. They leave explicit
services, raw TCP sockets and cluster traffic alone. In a Cap’n Proto
config, set `internetProxy = ()` to ignore the environment.
