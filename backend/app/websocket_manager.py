"""WebSocket connection manager: fan-out of live updates to all browsers."""
import asyncio
import json
from typing import Any, Dict, Set

from fastapi import WebSocket


class ConnectionManager:
    def __init__(self) -> None:
        self._active: Set[WebSocket] = set()
        self._lock = asyncio.Lock()

    @property
    def count(self) -> int:
        return len(self._active)

    async def connect(self, websocket: WebSocket) -> None:
        await websocket.accept()
        async with self._lock:
            self._active.add(websocket)

    async def disconnect(self, websocket: WebSocket) -> None:
        async with self._lock:
            self._active.discard(websocket)

    async def broadcast(self, message: Dict[str, Any]) -> None:
        """Send a JSON message to every client, dropping dead sockets."""
        if not self._active:
            return
        data = json.dumps(message, default=str)
        dead = []
        for websocket in list(self._active):
            try:
                await websocket.send_text(data)
            except Exception:
                dead.append(websocket)
        for websocket in dead:
            await self.disconnect(websocket)


manager = ConnectionManager()
