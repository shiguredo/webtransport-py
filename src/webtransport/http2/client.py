"""HTTP/2 クライアント

asyncio と TCP/TLS を使用した高レベル HTTP/2 クライアント実装。
"""

import asyncio
import ssl
from typing import TYPE_CHECKING, Self

from webtransport.webtransport_ext import http2 as http2_low

# 低レベル API の入力上限の写し (C++ 側は bindings/python_input.h の
# kMaxPythonInputBytes)。リクエストボディをヘッダー送出前に検査するために
# 持つ。C++ 側の値を変える場合はここも合わせて更新すること
_MAX_PYTHON_INPUT_BYTES = 1024 * 1024

# 接続断と TLS 終了処理中の失敗を表す例外
#
# close() と並行して受信しているとき、close_notify の送受信後にピアから
# アプリケーションデータが届くと ssl.SSLError
# (APPLICATION_DATA_AFTER_CLOSE_NOTIFY や RECORD_LAYER_FAILURE) になる。
# 接続終了の一環として扱い、生の ssl.SSLError を run() から漏らさない
_TRANSPORT_ERRORS = (ConnectionError, ssl.SSLError)

if TYPE_CHECKING:
    from collections.abc import Awaitable, Callable


class Client:
    """HTTP/2 クライアント

    asyncio を使用した非同期 HTTP/2 クライアント。

    Usage:
        client = Client(host="example.com", port=443)
        await client.connect()
        stream_id = await client.request("GET", "/")
        await client.run()
        await client.close()

        # または
        async with Client(host="example.com", port=443) as client:
            stream_id = await client.request("GET", "/")
            await client.run()
    """

    def __init__(
        self,
        host: str,
        port: int = 443,
        verify_peer: bool = True,
    ) -> None:
        """クライアントを初期化する

        Args:
            host: 接続先ホスト
            port: 接続先ポート
            verify_peer: サーバー証明書を検証するかどうか
        """
        self._host = host
        self._port = port
        self._verify_peer = verify_peer

        self._connection: http2_low.Connection | None = None
        self._reader: asyncio.StreamReader | None = None
        self._writer: asyncio.StreamWriter | None = None
        self._running = False
        self._connected = False
        # connect() 実行中フラグ (実行中の再入を拒否する)
        self._connecting = False

        self._on_headers: Callable[[int, list[tuple[str, str]]], Awaitable[None]] | None = None
        self._on_data: Callable[[int, bytes], Awaitable[None]] | None = None
        self._on_stream_end: Callable[[int], Awaitable[None]] | None = None

    @property
    def host(self) -> str:
        """接続先ホスト"""
        return self._host

    @property
    def port(self) -> int:
        """接続先ポート"""
        return self._port

    @property
    def is_connected(self) -> bool:
        """接続が確立しているかどうか"""
        return self._connected

    def on_headers(
        self,
        callback: Callable[[int, list[tuple[str, str]]], Awaitable[None]],
    ) -> None:
        """ヘッダー受信時のコールバックを設定する

        Args:
            callback: async def callback(stream_id: int, headers: list[tuple[str, str]]) -> None
        """
        self._on_headers = callback

    def on_data(
        self,
        callback: Callable[[int, bytes], Awaitable[None]],
    ) -> None:
        """データ受信時のコールバックを設定する

        Args:
            callback: async def callback(stream_id: int, data: bytes) -> None
        """
        self._on_data = callback

    def on_stream_end(
        self,
        callback: Callable[[int], Awaitable[None]],
    ) -> None:
        """ストリーム終了時のコールバックを設定する

        Args:
            callback: async def callback(stream_id: int) -> None
        """
        self._on_stream_end = callback

    async def _send_pending(self) -> None:
        """送信待ちデータを送信する

        send() は 1 フレームずつ返す。フロー制御で保留中のデータは
        send() が空を返すので、送出可能なフレームが尽きた時点で止まる。
        """
        if self._connection is None or self._writer is None:
            return

        while True:
            data = self._connection.send()
            if not data:
                return
            self._writer.write(data)
            await self._writer.drain()

    async def _receive(self) -> None:
        """データを受信する"""
        if self._connection is None or self._reader is None:
            return

        try:
            data = await asyncio.wait_for(self._reader.read(65535), timeout=0.1)
            if data:
                self._connection.receive(data)
            else:
                self._running = False
        except TimeoutError:
            pass
        except _TRANSPORT_ERRORS:
            # 接続断や TLS 終了処理中の失敗は接続終了として扱う
            self._running = False

    async def connect(self) -> bool:
        """サーバーに接続する

        Returns:
            接続に成功した場合は True

        Raises:
            RuntimeError: close() を挟まずに、接続済み・接続中、または前回の
                接続に使った transport (StreamWriter / ソケット) が残っている
                インスタンスへ再度 connect() を呼んだ場合 (close() が完了した
                後は再度接続できる)
        """
        # 接続断を run() が観測しても _connected は True のまま transport が
        # 死んで残る。close() は冒頭で _connected を False にしてから
        # transport を破棄するため、その間は transport だけが残る。どちらの
        # 状態でも再入は拒否する (close() の後は再入できる)
        if self._connected or self._connecting or self._writer is not None:
            raise RuntimeError("connect() has already been called")

        self._connecting = True
        try:
            if self._verify_peer:
                ssl_context = ssl.create_default_context()
            else:
                ssl_context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
                ssl_context.check_hostname = False
                ssl_context.verify_mode = ssl.CERT_NONE
            ssl_context.set_alpn_protocols(["h2"])

            self._reader, self._writer = await asyncio.open_connection(
                self._host,
                self._port,
                ssl=ssl_context,
            )

            config = http2_low.Config()
            config.is_server = False
            self._connection = http2_low.Connection.create_client(config)

            await self._send_pending()

            self._running = True
            self._connected = True
            return True
        except BaseException:
            # 失敗時は開いた接続を閉じて状態を戻す (同じインスタンスで
            # 再試行できるようにする)
            self._running = False
            self._connected = False
            if self._writer is not None:
                self._writer.close()
            self._reader = None
            self._writer = None
            raise
        finally:
            self._connecting = False

    async def request(
        self,
        method: str,
        path: str,
        headers: list[tuple[str, str]] | None = None,
        body: bytes | None = None,
    ) -> int:
        """HTTP リクエストを送信する

        ヘッダー送信からリクエスト終端までを一連で行う。ボディの有無に
        かかわらず send_data(..., eof=True) でストリームを終端するため、
        呼び出し後に同じストリームへ send_data しても送出されない。

        Args:
            method: HTTP メソッド
            path: リクエストパス
            headers: 追加のヘッダー
            body: リクエストボディ。 None のときは空ボディで終端する

        Returns:
            ストリーム ID

        Raises:
            ValueError: body が 1 MiB 超の場合
        """
        # ヘッダー送出後にボディで失敗するとストリームが未終端で残るため、
        # 送信前に長さを検査する (低レベル API の入力上限と同値)。検査は
        # 接続状態によらず入力の長さだけで決まる
        if body is not None and len(body) > _MAX_PYTHON_INPUT_BYTES:
            raise ValueError(
                f"request body must be at most {_MAX_PYTHON_INPUT_BYTES} bytes: got {len(body)}"
            )

        if self._connection is None:
            return -1

        request_headers: list[tuple[str, str]] = [
            (":method", method),
            (":path", path),
            (":scheme", "https"),
            (":authority", self._host),
        ]
        if headers is not None:
            request_headers.extend(headers)

        stream_id = self._connection.submit_request(request_headers)
        if stream_id < 0:
            return stream_id

        payload = b"" if body is None else body
        await self.send_data(stream_id, payload, eof=True)
        return stream_id

    async def send_data(self, stream_id: int, data: bytes, eof: bool = False) -> None:
        """ストリームにデータを送信する

        Client.request は呼び出し時にストリームを終端するため、 request が
        返した stream_id への追加送信は送出されない。チャンク送信が必要な
        場合は低レベル Connection.submit_request / send_data を使う。

        Args:
            stream_id: ストリーム ID
            data: 送信データ
            eof: ストリームを終了するか

        Raises:
            ValueError: 接続済みで data が 1 MiB 超の場合
        """
        if self._connection is None:
            return

        self._connection.send_data(stream_id, data, eof)
        await self._send_pending()

    async def run(self) -> None:
        """メインループを実行する

        接続が終了するまでブロックする。
        """
        if self._connection is None:
            raise RuntimeError("client is not connected")

        while self._running:
            await self._receive()
            if not self._running:
                break
            try:
                await self._send_pending()
            except _TRANSPORT_ERRORS:
                # 送信待ちの書き込み中に接続が切れた場合も接続終了として扱う
                self._running = False
                break

            while True:
                event = self._connection.next_event()
                if event is None:
                    break

                if event.type == http2_low.EventType.HEADERS:
                    if self._on_headers is not None:
                        await self._on_headers(event.stream_id, event.headers)

                elif event.type == http2_low.EventType.DATA:
                    if self._on_data is not None:
                        await self._on_data(event.stream_id, event.data)

                elif event.type == http2_low.EventType.STREAM_END:
                    if self._on_stream_end is not None:
                        await self._on_stream_end(event.stream_id)

                elif event.type == http2_low.EventType.GO_AWAY:
                    # RFC 9113 Section 6.8 の graceful shutdown: GOAWAY 受信後も
                    # 既存ストリームの送受信を継続する。新規ストリームの
                    # 開始は submit_request のガード (bindings 側) で抑止され、
                    # 接続終了は低レベルの is_closed() / ピアの接続クローズで
                    # 検知する
                    pass

            # フレームエラーで低レベルが自主クローズしたとき、GO_AWAY イベントも
            # TCP EOF も発火しないため、is_closed() を確認して終了する。
            # サーバー側 (server.py の _handle_client) と同じパターン
            if self._connection.is_closed():
                self._running = False

            # 受信のたびに固定 sleep を挟むと 1 チャンクあたりの遅延が
            # 積み上がり、大容量転送のスループット上限になる。待機は
            # _receive の reader.read() に任せ、ここでは 1 回譲るだけに
            # する
            await asyncio.sleep(0)

    async def close(self) -> None:
        """接続を閉じる"""
        self._running = False
        self._connected = False

        if self._connection is not None:
            self._connection.goaway()
            try:
                await self._send_pending()
            except OSError:
                # 接続断 (RST 等) では GOAWAY を送出できなくても閉じる処理へ進む
                # (h2.Client.close と同じ扱い)
                pass

        try:
            if self._writer is not None:
                self._writer.close()
                try:
                    await self._writer.wait_closed()
                except ssl.SSLError, ConnectionError, OSError:
                    # TLS の shutdown (unwrap) は、既に close_notify を送受信
                    # した transport では失敗し得る。閉じる処理は完了している
                    # ため握って先へ進む (h2.Client.close と同じ扱い)
                    pass
        finally:
            # close() 後の再接続で前回の接続を引き継がないよう参照を破棄する
            # (例外経路でも破棄する)
            self._reader = None
            self._writer = None

    async def __aenter__(self) -> Self:
        """非同期コンテキストマネージャーのエントリーポイント"""
        await self.connect()
        return self

    async def __aexit__(self, exc_type, exc_val, exc_tb) -> None:
        """非同期コンテキストマネージャーの終了処理"""
        await self.close()
