# POST text to get its SHA-256 and its word count.
import hashlib

from workers import Response, WorkerEntrypoint


class Default(WorkerEntrypoint):
    async def fetch(self, request):
        text = await request.text()
        return Response.json({
            "sha256": hashlib.sha256(text.encode()).hexdigest(),
            "words": len(text.split()),
        })
