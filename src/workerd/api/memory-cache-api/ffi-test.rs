// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::register_memory_cache_types;

#[test]
fn the_rtti_describes_memory_cache() {
    let bytes = jsg_test::describe_registered_types(register_memory_cache_types);
    let message =
        capnp::serialize::read_message(&mut bytes.as_slice(), capnp::message::ReaderOptions::new())
            .unwrap();
    let root = message
        .get_root::<rtti_capnp::structure_groups::Reader>()
        .unwrap();
    let structures = root.get_groups().unwrap().get(0).get_structures().unwrap();
    let cache = structures
        .iter()
        .find(|structure| structure.get_name().unwrap() == "MemoryCache")
        .expect("MemoryCache is described");
    // Every compatibility flag is off, so `delete` is not a member.
    let methods: Vec<String> = cache
        .get_members()
        .unwrap()
        .iter()
        .filter_map(|member| match member.which().unwrap() {
            rtti_capnp::member::Method(method) => {
                Some(method.unwrap().get_name().unwrap().to_string().unwrap())
            }
            _ => None,
        })
        .collect();
    assert_eq!(methods, ["read"]);
}
