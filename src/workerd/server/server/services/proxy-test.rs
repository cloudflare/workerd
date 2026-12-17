// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use capnp::message::Builder;

use super::*;

#[test]
fn endpoints() {
    assert!(endpoint("HTTP_PROXY", "").unwrap().is_none());
    for value in ["http://proxy", "http://[::1]:8080/"] {
        assert!(endpoint("HTTP_PROXY", value).unwrap().is_some());
    }
    for value in [
        "https://proxy",
        "http://user@proxy",
        "http://proxy/path",
        "http://proxy:bad",
        "http://proxy:0",
        "http://[]",
        "http://[::1]garbage:8080",
        "http://[not-an-ip]:8080",
    ] {
        assert!(endpoint("HTTP_PROXY", value).is_err());
    }
}

#[test]
fn routes() {
    let mut message = Builder::new_default();
    let mut conf = message.init_root::<internet_proxy::Builder<'_>>();
    conf.set_http("http://proxy:8080");
    conf.set_https("http://proxy:8081");
    conf.set_no_proxy(
        ".Example.org, direct:443, [::1]:80, 192.0.2.1, \
         *.example.net, bücher.test, 198.51.100.0/24",
    );
    let report = Reporter::new(Box::new(|_| panic!()), Box::new(|_| {}), false);
    let filter = Arc::new(PeerFilter::new(["public"], []).unwrap());
    let select = from_config(message.get_root_as_reader().unwrap(), filter, &report)
        .unwrap()
        .unwrap();
    let route = |s: &str| {
        select(&s.parse().unwrap())
            .unwrap()
            .map(|u| u.port_u16().unwrap())
    };
    assert_eq!(route("http://notexample.org/"), Some(8080));
    assert_eq!(route("https://example.net/"), Some(8081));
    assert_eq!(route("https://sub.example.net/"), None);
    assert_eq!(route("https://xn--bcher-kva.test/"), None);
    assert_eq!(route("https://198.51.100.42/"), None);
    assert_eq!(route("https://[::ffff:198.51.100.42]/"), None);
    assert_eq!(route("http://[::ffff:192.0.2.1]/"), None);
    assert_eq!(route("http://192.0.513/"), None);
    assert_eq!(route("https://198.51.101.42/"), Some(8081));
    assert_eq!(route("https://example.org/"), None);
    assert_eq!(route("http://www.EXAMPLE.org/"), None);
    assert_eq!(route("https://direct/"), None);
    assert_eq!(route("http://direct/"), Some(8080));
    assert_eq!(route("http://direct:443/"), None);
    assert_eq!(route("http://[::1]/"), None);
    assert_eq!(route("http://192.0.2.1/"), None);
    for host in [
        "127.0.0.1",
        "127.1",
        "0x7f000001",
        "0177.0.0.1",
        "2130706433",
    ] {
        assert!(
            select(&format!("https://{host}/").parse().unwrap()).is_err(),
            "{host}"
        );
    }
    let mut conf = message.get_root::<internet_proxy::Builder>().unwrap();
    conf.set_no_proxy("*");
    let filter = Arc::new(PeerFilter::new(["public"], []).unwrap());
    assert!(
        from_config(conf.into_reader(), filter, &report)
            .unwrap()
            .is_none()
    );
}
