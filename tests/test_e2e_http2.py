"""webtransport.http2 高レベル API テスト"""

import asyncio
import ssl
import time

import pytest

# TLS 層を迂回して流し込む壊れた TLS レコード
# (application_data を名乗るが、本体が 0 埋めで TLS レコードとして解釈できない)
_BROKEN_TLS_RECORD = b"\x17\x03\x03\x00\x10" + b"\x00" * 16


def _send_broken_tls_record(writer: asyncio.StreamWriter) -> None:
    """TLS 層を迂回し、生ソケットから壊れた TLS レコードを送る

    生ソケットを複製して直接書くため、SSL 層による暗号化やレコード分割を
    受けずにピアへ届き、ピアの TLS 層はレコード解析に失敗する。
    """
    raw_socket = writer.get_extra_info("socket")
    if raw_socket is None:
        raise RuntimeError("the stream is not backed by a socket")
    duplicated_socket = raw_socket.dup()
    try:
        duplicated_socket.sendall(_BROKEN_TLS_RECORD)
    finally:
        duplicated_socket.close()


def _server_port(server: asyncio.Server) -> int:
    """待ち受け中のサーバーが使っているポートを返す"""
    sockets = server.sockets
    if not sockets:
        raise RuntimeError("the server is not listening")
    return int(sockets[0].getsockname()[1])


def test_import_server_client():
    """Server と Client がインポートできることを確認"""
    from webtransport.http2 import Client, Server

    assert Server is not None
    assert Client is not None


def test_import_all():
    """全ての公開 API がインポートできることを確認"""
    from webtransport.http2 import (
        Client,
        Config,
        Connection,
        Event,
        EventType,
        ResponseWriter,
        Server,
        get_version,
        select_alpn,
    )

    assert Server is not None
    assert Client is not None
    assert Config is not None
    assert Connection is not None
    assert Event is not None
    assert EventType is not None
    assert ResponseWriter is not None
    assert get_version is not None
    assert select_alpn is not None


def test_server_init():
    """Server が初期化できることを確認"""
    from webtransport.http2 import Server

    server = Server(
        host="127.0.0.1",
        port=0,
        certfile="cert.pem",
        keyfile="key.pem",
    )
    assert server.host == "127.0.0.1"
    assert server.port == 0
    assert server.is_running is False


def test_client_init():
    """Client が初期化できることを確認"""
    from webtransport.http2 import Client

    client = Client(host="example.com", port=443)
    assert client.host == "example.com"
    assert client.port == 443
    assert client.is_connected is False


def test_client_init_default_port():
    """Client がデフォルトポートで初期化できることを確認"""
    from webtransport.http2 import Client

    client = Client(host="example.com")
    assert client.host == "example.com"
    assert client.port == 443


def test_server_callbacks():
    """Server のコールバック設定ができることを確認"""
    from webtransport.http2 import Server

    server = Server(
        host="127.0.0.1",
        port=0,
        certfile="cert.pem",
        keyfile="key.pem",
    )

    async def on_request(stream_id, headers, response_writer):
        pass

    async def on_data(stream_id, data, response_writer):
        pass

    server.on_request(on_request)
    server.on_data(on_data)

    assert server._on_request is not None
    assert server._on_data is not None


def test_client_callbacks():
    """Client のコールバック設定ができることを確認"""
    from webtransport.http2 import Client

    client = Client(host="example.com", port=443)

    async def on_headers(stream_id, headers):
        pass

    async def on_data(stream_id, data):
        pass

    async def on_stream_end(stream_id):
        pass

    client.on_headers(on_headers)
    client.on_data(on_data)
    client.on_stream_end(on_stream_end)

    assert client._on_headers is not None
    assert client._on_data is not None
    assert client._on_stream_end is not None


def test_server_properties():
    """Server のプロパティが正しく設定されることを確認"""
    from webtransport.http2 import Server

    server = Server(
        host="0.0.0.0",
        port=8443,
        certfile="/path/to/cert.pem",
        keyfile="/path/to/key.pem",
    )
    assert server.host == "0.0.0.0"
    assert server.port == 8443
    assert server.actual_port == 0
    assert server.is_running is False


def test_client_properties():
    """Client のプロパティが正しく設定されることを確認"""
    from webtransport.http2 import Client

    client = Client(host="www.google.com", port=443)
    assert client.host == "www.google.com"
    assert client.port == 443
    assert client.is_connected is False


@pytest.mark.asyncio
async def test_server_start_stop(test_certificates):
    """Server の開始と停止ができることを確認"""
    from webtransport.http2 import Server

    server = Server(
        host="127.0.0.1",
        port=0,
        certfile=test_certificates["certfile"],
        keyfile=test_certificates["keyfile"],
    )
    await server.start()
    assert server.is_running is True
    assert server.actual_port > 0

    await server.stop()
    assert server.is_running is False


@pytest.mark.asyncio
async def test_server_context_manager(test_certificates):
    """Server がコンテキストマネージャーとして使えることを確認"""
    from webtransport.http2 import Server

    async with Server(
        host="127.0.0.1",
        port=0,
        certfile=test_certificates["certfile"],
        keyfile=test_certificates["keyfile"],
    ) as server:
        assert server.is_running is True
        assert server.actual_port > 0

    assert server.is_running is False


@pytest.mark.asyncio
async def test_server_client_communication(test_certificates):
    """Server と Client 間で HTTP/2 通信ができることを確認"""
    from webtransport.http2 import Client, Server

    received_headers = []
    received_data = []
    client_headers_received = asyncio.Event()
    client_data_received = asyncio.Event()

    server = Server(
        host="127.0.0.1",
        port=0,
        certfile=test_certificates["certfile"],
        keyfile=test_certificates["keyfile"],
    )

    async def on_request(stream_id, headers, response_writer):
        response_headers = [
            (":status", "200"),
            ("content-type", "text/plain"),
        ]
        await response_writer.send_headers(stream_id, response_headers)
        await response_writer.send_data(stream_id, b"Hello, HTTP/2!", end_stream=True)

    server.on_request(on_request)

    await server.start()

    client = Client(
        host="127.0.0.1",
        port=server.actual_port,
        verify_peer=False,
    )

    async def on_client_headers(stream_id, headers):
        received_headers.extend(headers)
        client_headers_received.set()

    async def on_client_data(stream_id, data):
        received_data.append(data)
        client_data_received.set()

    client.on_headers(on_client_headers)
    client.on_data(on_client_data)

    await client.connect()
    assert client.is_connected is True

    stream_id = await client.request("GET", "/")
    assert stream_id >= 0

    async def run_client():
        try:
            await client.run()
        except asyncio.CancelledError:
            pass

    client_task = asyncio.create_task(run_client())

    await asyncio.wait_for(client_headers_received.wait(), timeout=5.0)
    await asyncio.wait_for(client_data_received.wait(), timeout=5.0)

    status_header = None
    for name, value in received_headers:
        if name == ":status":
            status_header = value
            break

    assert status_header == "200"
    assert received_data == [b"Hello, HTTP/2!"]

    client_task.cancel()
    await asyncio.gather(client_task, return_exceptions=True)

    await client.close()
    await server.stop()


@pytest.mark.asyncio
async def test_server_client_post_with_body(test_certificates):
    """POST のリクエストボディがサーバーに届き、エコーが返ることを確認

    Client.request に body を渡すとリクエストが終端され、サーバーの
    on_data でボディを受信できる。
    """
    from webtransport.http2 import Client, Server

    server_received_bodies: list[bytes] = []
    client_received_data: list[bytes] = []
    server_body_received = asyncio.Event()
    client_data_received = asyncio.Event()

    server = Server(
        host="127.0.0.1",
        port=0,
        certfile=test_certificates["certfile"],
        keyfile=test_certificates["keyfile"],
    )

    async def on_request(stream_id, headers, response_writer):
        # ヘッダー受信時点ではボディ待ち。応答は on_data で返す
        pass

    async def on_data(stream_id, data, response_writer):
        server_received_bodies.append(data)
        server_body_received.set()
        response_headers = [
            (":status", "200"),
            ("content-type", "application/octet-stream"),
        ]
        await response_writer.send_headers(stream_id, response_headers)
        await response_writer.send_data(stream_id, b"echo:" + data, end_stream=True)

    server.on_request(on_request)
    server.on_data(on_data)

    await server.start()

    client = Client(
        host="127.0.0.1",
        port=server.actual_port,
        verify_peer=False,
    )

    async def on_client_data(stream_id, data):
        client_received_data.append(data)
        client_data_received.set()

    client.on_data(on_client_data)

    await client.connect()
    assert client.is_connected is True

    stream_id = await client.request("POST", "/echo", body=b"payload")
    assert stream_id >= 0

    async def run_client():
        try:
            await client.run()
        except asyncio.CancelledError:
            pass

    client_task = asyncio.create_task(run_client())

    await asyncio.wait_for(server_body_received.wait(), timeout=5.0)
    await asyncio.wait_for(client_data_received.wait(), timeout=5.0)

    assert server_received_bodies == [b"payload"]
    assert client_received_data == [b"echo:payload"]

    client_task.cancel()
    await asyncio.gather(client_task, return_exceptions=True)

    await client.close()
    await server.stop()


@pytest.mark.asyncio
async def test_server_on_stream_end_fires_after_body(test_certificates):
    """Server.on_stream_end がリクエストボディ終端で発火することを確認

    POST のボディ受信完了を検知してから応答する。on_data が先に呼ばれ、
    on_stream_end は 1 回だけ、同じ stream_id で呼ばれる。
    """
    from webtransport.http2 import Client, Server

    calls: list[tuple[str, int]] = []
    received_bodies: list[bytes] = []
    stream_ended = asyncio.Event()
    client_data_received = asyncio.Event()

    server = Server(
        host="127.0.0.1",
        port=0,
        certfile=test_certificates["certfile"],
        keyfile=test_certificates["keyfile"],
    )

    async def on_request(stream_id, headers, response_writer):
        calls.append(("request", stream_id))

    async def on_data(stream_id, data, response_writer):
        calls.append(("data", stream_id))
        received_bodies.append(data)

    async def on_stream_end(stream_id, response_writer):
        calls.append(("stream_end", stream_id))
        stream_ended.set()
        # ボディ受信が完了してから応答する
        response_headers = [(":status", "200"), ("content-type", "text/plain")]
        await response_writer.send_headers(stream_id, response_headers)
        await response_writer.send_data(stream_id, b"done", end_stream=True)

    server.on_request(on_request)
    server.on_data(on_data)
    server.on_stream_end(on_stream_end)

    await server.start()

    client = Client(
        host="127.0.0.1",
        port=server.actual_port,
        verify_peer=False,
    )

    received: list[bytes] = []

    async def on_client_data(stream_id, data):
        received.append(data)
        client_data_received.set()

    client.on_data(on_client_data)

    await client.connect()

    stream_id = await client.request("POST", "/echo", body=b"payload")
    assert stream_id >= 0

    async def run_client():
        try:
            await client.run()
        except asyncio.CancelledError:
            pass

    client_task = asyncio.create_task(run_client())

    await asyncio.wait_for(stream_ended.wait(), timeout=5.0)
    await asyncio.wait_for(client_data_received.wait(), timeout=5.0)

    # on_request → on_data → on_stream_end の順で 1 回ずつ呼ばれる
    assert calls == [("request", stream_id), ("data", stream_id), ("stream_end", stream_id)]
    assert received_bodies == [b"payload"]
    assert received == [b"done"]

    client_task.cancel()
    await asyncio.gather(client_task, return_exceptions=True)

    await client.close()
    await server.stop()


@pytest.mark.asyncio
async def test_server_on_stream_end_fires_for_bodyless_request(test_certificates):
    """ボディなしリクエストでも Server.on_stream_end が発火することを確認

    HEADERS に END_STREAM が付くリクエスト (GET など) では on_data は
    呼ばれず、on_stream_end だけが 1 回呼ばれる。
    """
    from webtransport.http2 import Client, Server

    calls: list[tuple[str, int]] = []
    stream_ended = asyncio.Event()
    client_headers_received = asyncio.Event()

    server = Server(
        host="127.0.0.1",
        port=0,
        certfile=test_certificates["certfile"],
        keyfile=test_certificates["keyfile"],
    )

    async def on_request(stream_id, headers, response_writer):
        calls.append(("request", stream_id))

    async def on_data(stream_id, data, response_writer):
        calls.append(("data", stream_id))

    async def on_stream_end(stream_id, response_writer):
        calls.append(("stream_end", stream_id))
        stream_ended.set()
        response_headers = [(":status", "204")]
        await response_writer.send_headers(stream_id, response_headers)
        await response_writer.send_data(stream_id, b"", end_stream=True)

    server.on_request(on_request)
    server.on_data(on_data)
    server.on_stream_end(on_stream_end)

    await server.start()

    client = Client(
        host="127.0.0.1",
        port=server.actual_port,
        verify_peer=False,
    )

    async def on_client_headers(stream_id, headers):
        client_headers_received.set()

    client.on_headers(on_client_headers)

    await client.connect()

    stream_id = await client.request("GET", "/empty")
    assert stream_id >= 0

    async def run_client():
        try:
            await client.run()
        except asyncio.CancelledError:
            pass

    client_task = asyncio.create_task(run_client())

    await asyncio.wait_for(stream_ended.wait(), timeout=5.0)
    await asyncio.wait_for(client_headers_received.wait(), timeout=5.0)

    # on_data は呼ばれず、on_stream_end は 1 回だけ呼ばれる
    assert calls == [("request", stream_id), ("stream_end", stream_id)]

    client_task.cancel()
    await asyncio.gather(client_task, return_exceptions=True)

    await client.close()
    await server.stop()


@pytest.mark.asyncio
async def test_client_run_exits_on_close(test_certificates):
    """Client.run() 実行中に close() が呼ばれると run() が終了することを回帰確認する

    close() は最初の await より前に同期的に _running = False を立てるため、
    次のループ頭で run() が抜ける。is_closed() チェック追加が既存経路の
    挙動を壊していないことを確認するための回帰テスト。
    """
    from webtransport.http2 import Client, Server

    server = Server(
        host="127.0.0.1",
        port=0,
        certfile=test_certificates["certfile"],
        keyfile=test_certificates["keyfile"],
    )
    await server.start()

    client = Client(
        host="127.0.0.1",
        port=server.actual_port,
        verify_peer=False,
    )
    await client.connect()
    assert client.is_connected is True

    # run() をバックグラウンドで起動し、SETTINGS 交換 1 周分待ってから close() を呼ぶ
    run_task = asyncio.create_task(client.run())
    await asyncio.sleep(0.05)

    await client.close()

    # 追加した is_closed() チェックが既存 close 経路を壊していなければ数秒以内に終了する
    await asyncio.wait_for(run_task, timeout=3.0)
    assert run_task.done() is True

    await server.stop()


@pytest.mark.asyncio
async def test_client_run_exits_on_tls_record_error(test_certificates):
    """Client.run() が受信中の TLS レコードエラーを接続終了として扱うことを確認する

    同時クローズ時にピアが close_notify の後へアプリケーションデータを送ると、
    reader.read() から ssl.SSLError (APPLICATION_DATA_AFTER_CLOSE_NOTIFY など) が
    発生する。ここでは実ソケットと実 TLS を使い、ピアが壊れた TLS レコードを
    送り込んで、run() が生の ssl.SSLError を漏らさず終了することを再現する。
    """
    from webtransport.http2 import Client

    server_context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    server_context.load_cert_chain(
        test_certificates["certfile"],
        test_certificates["keyfile"],
    )
    server_context.set_alpn_protocols(["h2"])

    # ピアがクライアントの HTTP/2 接続前言を受け取ったことを知らせる
    peer_ready = asyncio.Event()
    # テスト本体からピアへ壊れた TLS レコードの送出を指示する
    send_broken_record = asyncio.Event()
    # ピアが壊れた TLS レコードを送り終えたことを知らせる
    broken_record_sent = asyncio.Event()
    # テスト終了までピアの接続を開いたままにするための合図
    peer_release = asyncio.Event()

    async def on_peer_connection(
        reader: asyncio.StreamReader,
        writer: asyncio.StreamWriter,
    ) -> None:
        try:
            # クライアントの HTTP/2 接続前言と SETTINGS を受け取ってから
            # クライアントの run() が受信待ちに入るのを待つ
            await asyncio.wait_for(reader.read(65535), timeout=5.0)
            peer_ready.set()
            await asyncio.wait_for(send_broken_record.wait(), timeout=5.0)
            _send_broken_tls_record(writer)
            broken_record_sent.set()
            await asyncio.wait_for(peer_release.wait(), timeout=5.0)
        finally:
            writer.close()

    peer_server = await asyncio.start_server(
        on_peer_connection,
        "127.0.0.1",
        0,
        ssl=server_context,
    )
    client = Client(
        host="127.0.0.1",
        port=_server_port(peer_server),
        verify_peer=False,
    )
    await client.connect()
    run_task = asyncio.create_task(client.run())
    try:
        await asyncio.wait_for(peer_ready.wait(), timeout=5.0)
        send_broken_record.set()
        await asyncio.wait_for(broken_record_sent.wait(), timeout=5.0)
        # ssl.SSLError を接続終了として扱わない実装ではここで例外になる。
        # TLS レコードエラーを接続終了として扱えば例外なしで完了する
        await asyncio.wait_for(run_task, timeout=3.0)
        assert run_task.done() is True
    finally:
        send_broken_record.set()
        peer_release.set()
        await client.close()
        peer_server.close()
        await peer_server.wait_closed()


@pytest.mark.asyncio
async def test_client_run_exits_on_low_level_force_close(test_certificates):
    """低レベルの自主クローズで Client.run() が終了することを単独検証する

    フレームエラーで `nghttp2_conn_read` / `nghttp2_conn_write` が負値を
    返した経路では GO_AWAY イベントも TCP EOF も発火しないため、`run()` は
    低レベルの `is_closed()` を見て終了する。この負値経路は Python から
    誘発困難なため、テスト専用 `_test_force_close()` で同じ状態を作る。
    """
    from webtransport.http2 import Client, Server

    server = Server(
        host="127.0.0.1",
        port=0,
        certfile=test_certificates["certfile"],
        keyfile=test_certificates["keyfile"],
    )
    await server.start()

    client = Client(
        host="127.0.0.1",
        port=server.actual_port,
        verify_peer=False,
    )
    await client.connect()
    assert client.is_connected is True

    run_task = asyncio.create_task(client.run())
    await asyncio.sleep(0.05)
    assert not run_task.done()

    # GO_AWAY も TCP EOF も close() も使わずに低レベルを閉じる
    client._connection._test_force_close()

    # is_closed() チェックが効いていれば数秒以内に run() が終了する
    await asyncio.wait_for(run_task, timeout=3.0)
    assert run_task.done() is True

    await client.close()
    await server.stop()


@pytest.mark.asyncio
async def test_client_run_continues_after_goaway_injection(test_certificates):
    """GOAWAY フレーム受信後も Client.run() が継続することを回帰確認する

    低レベル Connection.receive() に GOAWAY フレームのバイト列を直接注入する。
    RFC 9113 Section 6.8 の graceful shutdown により、GOAWAY 受信後も接続は
    閉じず run() は継続する (既存ストリームの処理を完了させる)。クライアント
    の close() で run() が終了することを確認する。既存ストリームの処理継続と
    レスポンス送出の詳細は低レベルテスト (test_http2_message_ext.py の
    test_http2_goaway_after_response_delivered) で検証する。
    """
    from webtransport.http2 import Client, Server

    server = Server(
        host="127.0.0.1",
        port=0,
        certfile=test_certificates["certfile"],
        keyfile=test_certificates["keyfile"],
    )
    await server.start()

    client = Client(
        host="127.0.0.1",
        port=server.actual_port,
        verify_peer=False,
    )
    await client.connect()
    assert client.is_connected is True

    run_task = asyncio.create_task(client.run())
    # SETTINGS 交換で 1 周分待ってから注入する
    await asyncio.sleep(0.05)

    # GOAWAY フレーム (Length=8, Type=7, Flags=0, StreamID=0,
    # Payload=Last-Stream-ID:0, Error-Code:NO_ERROR)
    goaway_frame = (
        b"\x00\x00\x08"  # Length: 8
        b"\x07"  # Type: GOAWAY
        b"\x00"  # Flags
        b"\x00\x00\x00\x00"  # Stream ID: 0
        b"\x00\x00\x00\x00"  # Last-Stream-ID: 0
        b"\x00\x00\x00\x00"  # Error Code: NO_ERROR
    )
    assert client._connection is not None
    client._connection.receive(goaway_frame)

    # GO_AWAY 受信後も run() は終了しない (graceful shutdown の継続)
    await asyncio.sleep(0.1)
    assert run_task.done() is False

    # クライアントの close() で run() が終了する
    await client.close()
    await asyncio.wait_for(run_task, timeout=3.0)
    assert run_task.done() is True

    await server.stop()


@pytest.mark.asyncio
async def test_stop_while_client_connected(test_certificates):
    """クライアント接続中に stop() が復帰する"""
    from webtransport.http2 import Client, Server

    server = Server(
        host="127.0.0.1",
        port=0,
        certfile=test_certificates["certfile"],
        keyfile=test_certificates["keyfile"],
    )
    await server.start()

    client = Client(
        host="127.0.0.1",
        port=server.actual_port,
        verify_peer=False,
    )
    await client.connect()
    assert client.is_connected is True

    async def run_client() -> None:
        try:
            await client.run()
        except asyncio.CancelledError:
            pass
        except OSError:
            # サーバー停止による TCP 切断も終了として扱う
            pass

    client_task = asyncio.create_task(run_client())
    # タスクが起動して接続中であることを確認する (停止後の終了と区別する)
    await asyncio.sleep(0.05)
    assert not client_task.done()
    try:
        # 接続中の stop() は 500 ms 以内に復帰する
        start = time.monotonic()
        await server.stop()
        assert time.monotonic() - start < 0.5

        # クライアントは TCP 切断を検知して run() が終了する
        await asyncio.wait_for(client_task, timeout=5.0)
    finally:
        if not client_task.done():
            client_task.cancel()
            await asyncio.gather(client_task, return_exceptions=True)
        try:
            await client.close()
        except OSError:
            pass


@pytest.mark.asyncio
async def test_server_large_response_throughput(test_certificates):
    """4 MiB のレスポンスがサーバーから短時間で転送されることを確認

    nghttp2-v2 の nghttp2_conn_write は 1 回の呼び出しでアプリ提供バッファ
    (16384 バイト) 分のフレーム群を返す。Server が send() を空が返るまで
    drain する実装で 4 MiB の転送が数秒以内に完了することを確認する。
    """
    from webtransport.http2 import Client, Server

    size = 4 * 1024 * 1024
    body = bytes(range(256)) * (size // 256)
    client_received = 0
    stream_ended = False
    completed = asyncio.Event()

    server = Server(
        host="127.0.0.1",
        port=0,
        certfile=test_certificates["certfile"],
        keyfile=test_certificates["keyfile"],
    )

    async def on_request(stream_id, headers, response_writer):
        await response_writer.send_headers(stream_id, [(":status", "200")])
        # 単回の送信には 1 MiB の入力上限があるため、上限未満のチャンクに
        # 分けて送る (最後のチャンクで end_stream を立てる)
        chunk_size = 256 * 1024
        for offset in range(0, len(body), chunk_size):
            chunk = body[offset : offset + chunk_size]
            is_last = offset + chunk_size >= len(body)
            await response_writer.send_data(stream_id, chunk, end_stream=is_last)

    server.on_request(on_request)

    await server.start()

    client = Client(
        host="127.0.0.1",
        port=server.actual_port,
        verify_peer=False,
    )

    async def on_client_data(stream_id, data):
        # クライアントのコールバックは await されるため async で定義する
        nonlocal client_received
        client_received += len(data)
        if client_received >= size:
            completed.set()

    async def on_client_stream_end(stream_id):
        # 全チャンクを送った後に END_STREAM が届いたことを記録する
        nonlocal stream_ended
        stream_ended = True

    client.on_data(on_client_data)
    client.on_stream_end(on_client_stream_end)

    await client.connect()

    async def run_client():
        try:
            await client.run()
        except asyncio.CancelledError:
            pass

    client_task = asyncio.create_task(run_client())

    try:
        stream_id = await client.request("GET", "/large")
        assert stream_id >= 0

        started = time.monotonic()
        await asyncio.wait_for(completed.wait(), timeout=10.0)
        elapsed = time.monotonic() - started

        assert client_received == size
        # 最後のチャンクの END_STREAM が届いたことまで表明する
        assert stream_ended is True
        # drain 化前は 13 秒以上かかっていた。CI の負荷変動を考慮して 5 秒を
        # 上限にする (実測は 1 秒未満)
        assert elapsed < 5.0, f"大容量レスポンスに {elapsed:.2f} 秒かかりました"
    finally:
        client_task.cancel()
        await asyncio.gather(client_task, return_exceptions=True)

        await client.close()
        await server.stop()


@pytest.mark.asyncio
async def test_response_writer_drains_all_pending_frames(test_certificates):
    """ResponseWriter.drain が送信待ちフレームをすべて送出することを確認

    nghttp2-v2 の nghttp2_conn_write はバッファに収まる範囲のフレームを
    まとめて返す。drain が空を返すまで繰り返すことを、複数フレームに
    なるレスポンスで確認する。
    """
    from webtransport.http2 import Client, Server

    # 1 フレーム (max_frame_size 16384) を超えるボディを積む
    body = b"y" * (48 * 1024)
    client_received = 0
    completed = asyncio.Event()

    server = Server(
        host="127.0.0.1",
        port=0,
        certfile=test_certificates["certfile"],
        keyfile=test_certificates["keyfile"],
    )

    async def on_request(stream_id, headers, response_writer):
        await response_writer.send_headers(stream_id, [(":status", "200")])
        await response_writer.send_data(stream_id, body, end_stream=True)

    server.on_request(on_request)

    await server.start()

    client = Client(
        host="127.0.0.1",
        port=server.actual_port,
        verify_peer=False,
    )

    async def on_client_data(stream_id, data):
        nonlocal client_received
        client_received += len(data)
        if client_received >= len(body):
            completed.set()

    client.on_data(on_client_data)

    await client.connect()

    async def run_client():
        try:
            await client.run()
        except asyncio.CancelledError:
            pass

    client_task = asyncio.create_task(run_client())

    try:
        stream_id = await client.request("GET", "/multi-frame")
        assert stream_id >= 0

        await asyncio.wait_for(completed.wait(), timeout=10.0)
        assert client_received == len(body)
    finally:
        client_task.cancel()
        await asyncio.gather(client_task, return_exceptions=True)

        await client.close()
        await server.stop()
