// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Forward proxies for the implicit internet service.

use std::io;
use std::net::IpAddr;
use std::sync::Arc;

use http::Uri;
use http::uri::Scheme;
use ipnet::IpNet;
use kj_hyper::client::Proxy;
use url::Host;
use workerd_capnp::internet_proxy;

use super::network::PeerFilter;
use super::network::covers;
use crate::Result;
use crate::config::Reporter;
use crate::config::text;

/// Check a proxy endpoint from the CLI environment or the server config.
pub fn endpoint(name: &str, value: &str) -> Result<Option<Uri>> {
    if value.is_empty() {
        return Ok(None);
    }
    // Never print the value. It might contain credentials.
    let invalid = || kj::failed!("{name}: expected http://host[:port] without credentials");
    let uri = value.parse::<Uri>().map_err(|_| invalid())?;
    let authority = uri.authority().ok_or_else(invalid)?;
    let host = authority.host();
    let suffix = authority.as_str().strip_prefix(host).ok_or_else(invalid)?;
    let valid_port = suffix.is_empty()
        || suffix
            .strip_prefix(':')
            .and_then(|port| port.parse::<u16>().ok())
            .is_some_and(|port| port != 0);
    if uri.scheme() != Some(&Scheme::HTTP)
        || uri.path() != "/"
        || uri.query().is_some()
        || value.contains(['@', '#'])
        || Host::parse(host).is_err()
        || !valid_port
    {
        return Err(invalid());
    }
    Ok(Some(uri))
}

enum Exclusion {
    Domain(String),
    Subdomains(String),
    Network(IpNet),
}

fn exclusion(rule: &str) -> Option<(Exclusion, Option<u16>)> {
    if let Ok(range) = rule.parse::<IpNet>() {
        return Some((Exclusion::Network(range), None));
    }
    let (name, port) = match rule.rsplit_once(':') {
        Some((name, port)) if !name.contains(':') || name.ends_with(']') => {
            (name, Some(port.parse().ok()?))
        }
        _ => (rule, None),
    };
    if let Ok(ip) = name.trim_matches(['[', ']']).parse::<IpAddr>() {
        return Some((Exclusion::Network(ip.into()), port));
    }
    // Use the same ASCII spelling as a fetch URL, including for internationalized names.
    let domain = name.strip_prefix("*.").unwrap_or(name).trim_matches('.');
    let Host::Domain(domain) = Host::parse(domain).ok()? else {
        return None;
    };
    if domain.is_empty() || domain.contains('*') {
        return None;
    }
    let rule = if name.starts_with("*.") {
        Exclusion::Subdomains(format!(".{domain}"))
    } else {
        Exclusion::Domain(domain)
    };
    Some((rule, port))
}

pub(super) fn from_config(
    conf: internet_proxy::Reader<'_>,
    filter: Arc<PeerFilter>,
    report: &Reporter,
) -> Result<Option<Proxy>> {
    let http = endpoint("internetProxy.http", &text(conf.get_http())?)?;
    let https = endpoint("internetProxy.https", &text(conf.get_https())?)?;
    if http.is_none() && https.is_none() {
        return Ok(None);
    }
    let mut exclusions = Vec::new();
    for (i, rule) in text(conf.get_no_proxy())?
        .split(',')
        .map(str::trim)
        .enumerate()
    {
        match rule {
            "*" => return Ok(None),
            "" => {}
            _ => match exclusion(rule) {
                Some(rule) => exclusions.push(rule),
                None => report.warning(format!("Ignoring invalid NO_PROXY entry {}.", i + 1)),
            },
        }
    }
    report.warning("The outbound proxy resolves hostnames and must block non-public destinations.");
    Ok(Some(Box::new(move |uri| {
        let (proxy, default_port) = if uri.scheme() == Some(&Scheme::HTTPS) {
            (&https, 443)
        } else {
            (&http, 80)
        };
        let Some(proxy) = proxy else { return Ok(None) };
        // Legacy fetch URLs can still use noncanonical IPv4 spellings.
        let host = uri.host().unwrap_or_default().trim_end_matches('.');
        let parsed =
            Host::parse(host).map_err(|e| io::Error::new(io::ErrorKind::InvalidInput, e))?;
        let ip = match &parsed {
            Host::Ipv4(ip) => Some(IpAddr::V4(*ip)),
            Host::Ipv6(ip) => Some(IpAddr::V6(*ip)),
            Host::Domain(_) => None,
        };
        let port = uri.port_u16().unwrap_or(default_port);
        for (rule, expected) in &exclusions {
            if expected.is_some_and(|p| p != port) {
                continue;
            }
            let bypass = match (rule, &parsed) {
                (Exclusion::Network(range), _) => ip.is_some_and(|ip| covers(range, ip)),
                (Exclusion::Domain(name), Host::Domain(host)) => {
                    host == name || host.strip_suffix(name).is_some_and(|s| s.ends_with('.'))
                }
                (Exclusion::Subdomains(suffix), Host::Domain(host)) => host.ends_with(suffix),
                _ => false,
            };
            if bypass {
                return Ok(None);
            }
        }
        // The proxy resolves names and applies its own destination policy. For literal
        // addresses we can still enforce the public network filter before contacting it.
        if let Some(ip) = ip
            && !filter.allows(ip)
        {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                format!("connecting to {host}:{port} is not allowed"),
            ));
        }
        Ok(Some(proxy.clone()))
    })))
}

#[cfg(test)]
#[path = "proxy-test.rs"]
mod tests;
