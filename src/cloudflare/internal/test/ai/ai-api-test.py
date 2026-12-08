# Copyright (c) 2024 Cloudflare, Inc.
# Licensed under the Apache 2.0 license found in the LICENSE file or at:
#     https://opensource.org/licenses/Apache-2.0

from workers import WorkerEntrypoint


class Default(WorkerEntrypoint):
    async def test(self):
        resp = await self.env.ai.run("testModel", {"prompt": "test"})
        assert resp.response == "model response"

        # Test request id is present
        assert self.env.ai.lastRequestId == "3a1983d7-1ddd-453a-ab75-c4358c91b582"
