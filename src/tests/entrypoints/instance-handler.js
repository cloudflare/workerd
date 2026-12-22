// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The only module of a service of its own (see the .wd-test files). A C++
// instance is a JSG object that cannot cross a startup snapshot, so the
// export would make the main service of a C++ cell start without one in the
// @all-autogates variant; this service does.

import { WorkerEntrypoint } from 'cloudflare:workers';

// An instance is an object, so as an export it is a handler object, whose own
// fetch() is called.
export const instanceHandler = new WorkerEntrypoint({}, {});
instanceHandler.fetch = () => new Response('instance fetch');
