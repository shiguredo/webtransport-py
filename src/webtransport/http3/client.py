"""HTTP/3 クライアント

asyncio と UDP を使用した高レベル HTTP/3 クライアント実装。
"""

import asyncio
import logging
import socket
from typing import TYPE_CHECKING, Any, Self

from webtransport._h3_uni_streams import bind_http3_uni_streams, open_http3_uni_streams
from webtransport._udp_socket import (
    client_timeout_seconds,
    destination_for_packet,
    normalize_addr,
    recv_datagrams_any,
    resolve_remote,
    send_pending_packets,
)
from webtransport.exceptions import (
    ConnectFailedError,
    ConnectTimeoutError,
    WebTransportError,
)
from webtransport.http3.exceptions import Http3ConnectionError, Http3ErrorCode
from webtransport.quic.exceptions import (
    QuicConnectionError,
    QuicHandshakeError,
    connection_error,
    quic_terminal_error,
)
from webtransport.webtransport_ext import http3 as http3_low
from webtransport.webtransport_ext import quic as quic_low

# 低レベル API の入力上限の写し (C++ 側は bindings/python_input.h の
# kMaxPythonInputBytes)。リクエストボディをヘッダー送出前に検査するために
# 持つ。C++ 側の値を変える場合はここも合わせて更新すること
_MAX_PYTHON_INPUT_BYTES = 1024 * 1024

if TYPE_CHECKING:
    from collections.abc import Awaitable, Callable

logger = logging.getLogger(__name__)


class Client:
    """HTTP/3 クライアント

    asyncio を使用した非同期 HTTP/3 クライアント。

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

    request() はヘッダー送信からリクエスト終端 (fin) までを一連で行うため、
    終端を待って応答するサーバーでも応答が返る。
    """

    def __init__(
        self,
        host: str,
        port: int = 443,
        idle_timeout_ns: int = 30_000_000_000,
        verify_peer: bool = True,
        ca_file: str | None = None,
        verify_callback: Callable[[list[bytes]], bool] | None = None,
    ) -> None:
        """クライアントを初期化する

        Args:
            host: 接続先ホスト
            port: 接続先ポート
            idle_timeout_ns: アイドルタイムアウト (ナノ秒)
            verify_peer: サーバー証明書を検証するかどうか
            ca_file: CA 証明書ファイルパス
            verify_callback: ピア証明書検証コールバック
        """
        self._host = host
        self._port = port
        self._idle_timeout_ns = idle_timeout_ns
        self._verify_peer = verify_peer
        self._ca_file = ca_file
        self._verify_callback = verify_callback

        self._quic_connection: quic_low.Connection | None = None
        self._http3_connection: http3_low.Connection | None = None
        self._socket: socket.socket | None = None
        # マイグレーション前のソケットとそのローカルアドレス。移行後も
        # 旧パスからの NEW_CONNECTION_ID や ACK を受け取れるよう close()
        # まで保持する
        self._retired_sockets: list[tuple[socket.socket, tuple[str, int]]] = []
        # bind 後のローカルアドレス (host, port)
        self._local_addr: tuple[str, int] | None = None
        # 接続中のリモートアドレス (数値 IP。試行ごとに設定する)
        self._remote_addr: tuple[str, int] | None = None
        self._running = False
        self._connected = False
        # connect() 実行中フラグ (実行中の再入を拒否する)
        self._connecting = False
        # 接続がエラーで終了した場合の原因 (run() が送出する)
        self._terminal_error: WebTransportError | None = None
        self._control_stream_id = -1

        self._on_headers: Callable[[int, list[tuple[str, str]]], Awaitable[None]] | None = None
        self._on_data: Callable[[int, bytes], Awaitable[None]] | None = None
        self._on_stream_end: Callable[[int], Awaitable[None]] | None = None
        self._on_connection_error: Callable[[int, str], Awaitable[None]] | None = None
        # 直前の Error イベントで得た H3 ワイヤーエラーコードとメッセージ。
        # _close_on_h3_error が QUIC CONNECTION_CLOSE に載せる
        self._h3_error_code: int = Http3ErrorCode.GENERAL_PROTOCOL_ERROR
        self._h3_error_message: str = "http3 protocol error"
        self._on_stream_reset: Callable[[int, int], Awaitable[None]] | None = None
        # 受信待ちの上限 (秒)。run() が QUIC のタイマー期限に合わせて更新する
        self._wait = 0.1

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

        同一の受信バッチに完備した HEADERS とピア起点のリセットが並ぶ場合は、
        先に到着した HEADERS の本コールバックが `on_stream_reset` より先に
        呼ばれる。複数のリセットは到着順に通知され、同一バッチに接続終了が
        並んでも通知は失われない。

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

    def on_connection_error(
        self,
        callback: Callable[[int, str], Awaitable[None]],
    ) -> None:
        """HTTP/3 プロトコルエラー検知時のコールバックを設定する

        低レベルが nghttp3 の負値 return で自主クローズしたときに、RFC 9114
        Section 8.1 の H3 ワイヤーエラーコードとメッセージが渡される。接続は
        この後 QUIC CONNECTION_CLOSE で閉じられる。

        Args:
            callback: async def callback(error_code: int, error_message: str) -> None
        """
        self._on_connection_error = callback

    def on_stream_end(
        self,
        callback: Callable[[int], Awaitable[None]],
    ) -> None:
        """ストリーム終了時のコールバックを設定する

        クライアントが受信したレスポンスストリームの QUIC FIN (ストリーム
        終端) を検知したときに呼ばれる。RESET / キャンセルで終了した場合
        は呼ばれず、on_stream_reset が担う。

        Args:
            callback: async def callback(stream_id: int) -> None
        """
        self._on_stream_end = callback

    def on_stream_reset(
        self,
        callback: Callable[[int, int], Awaitable[None]],
    ) -> None:
        """ストリームリセット受信時のコールバックを設定する

        ピアのリセットは nghttp3 へ転送され、そのストリームの読み取りが中断
        される (受信途中のヘッダーブロックと未送信の送信データは破棄される)。
        同一の受信バッチに完備した HEADERS が並ぶ場合は、先に到着した
        HEADERS / DATA のコールバックが本コールバックより先に呼ばれる。
        複数のリセットは到着順に通知され、同一バッチに接続終了が並んでも
        通知は失われない。

        Args:
            callback: async def callback(stream_id: int, error_code: int) -> None
        """
        self._on_stream_reset = callback

    # 実装は _udp_socket.normalize_addr に集約する (self を使わないため staticmethod)
    _normalize_addr = staticmethod(normalize_addr)

    def _destination_for_packet(
        self,
        packet: quic_low.Packet,
    ) -> tuple[str, int]:
        """パケットの送信先アドレスを決める (実装は _udp_socket に集約)"""
        return destination_for_packet(packet, self._remote_addr, self._host, self._port)

    async def _send_pending(self) -> int:
        """送信待ちデータを送出できるだけ送出する

        send() は輻輳ウィンドウの枯渇・フロー制御・送信待ちの解消のいずれかで
        必ず None を返すため、None まで drain しても戻ってこなくならない。

        Returns:
            送信したパケット数
        """
        if self._quic_connection is None or self._http3_connection is None:
            return 0
        if self._socket is None:
            return 0

        for stream_id, stream_data, fin in self._http3_connection.get_streams_to_send():
            # 上位層が組み立てたワイヤデータは入力サイズの検査対象外
            self._quic_connection._send_stream_data_unchecked(stream_id, stream_data, fin)

        return await send_pending_packets(
            self._socket,
            self._quic_connection,
            self._remote_addr,
            self._host,
            self._port,
        )

    async def _drain_all(self) -> None:
        """QUIC の送信キューにあるパケットをすべて送出する

        close() 後は draining 状態に入って新規データ生成が止まるため、
        _send_pending の 1 パケット制約 (ACK 待ちでハングする懸念) は該当しない。
        CONNECTION_CLOSE を含む残存パケットを確実にピアへ送出するために使用する。
        低レベル QUIC 側の実装バグで send() が延々とパケットを返し続けても
        run() 全体が凍らないよう、防御的に上限を設ける。
        """
        if self._quic_connection is None or self._socket is None:
            return

        loop = asyncio.get_running_loop()
        # 通常は 1〜数パケットで返り値が None になる。64 は防御的な上限
        for _ in range(64):
            packet = self._quic_connection.send()
            if packet is None:
                return
            await loop.sock_sendto(
                self._socket,
                packet.data,
                self._destination_for_packet(packet),
            )

    async def _close_on_h3_error(self) -> None:
        """HTTP/3 プロトコルエラー検知時に QUIC を閉じて run() を終了する

        RFC 9114 Section 5.3 (Immediate Application Closure) に沿って
        QUIC CONNECTION_CLOSE を送出したうえで _running を落とす。
        error_code は直前の Error イベントで得た RFC 9114 Section 8.1 の
        H3 ワイヤーコードを使う。Error イベントを経ずに閉じた場合
        (テスト専用の強制クローズ等) は Http3ErrorCode.GENERAL_PROTOCOL_ERROR を使う。
        """
        if self._quic_connection is not None and not self._quic_connection.is_closed():
            self._quic_connection.close(self._h3_error_code, self._h3_error_message)
            await self._drain_all()
        self._running = False
        self._connected = False

    async def _receive(self, timeout: float = 0.1) -> int:
        """データを受信する

        timeout は最初の 1 パケットを待つ上限。呼び出し側は QUIC の次の
        タイムアウト期限に合わせて渡す。

        ソケットに溜まっている分は non-blocking で読み切る。1 回の
        ウェイクアップで 1 パケットしか読まないと、ループ 1 周あたりの
        待機とイベント処理がそのままスループット上限になる。受信した
        パケットの処理時刻は ngtcp2 の RTT 計測にも使われるため、読むのが
        遅れると RTT が過大に見積もられ pacing と PTO も過大になる。

        待機には `recv_datagrams_any` を使い、移行後は旧ソケットも同時に
        待つ。`asyncio.wait_for` で
        `loop.sock_recvfrom` を包むと、macOS の kqueue セレクタでタイム
        アウト時にパケットの読み取り可能通知が失われる
        (src/webtransport/_udp_socket.py の `wait_socket_readable` 参照)。

        Returns:
            受信したパケット数
        """
        if self._quic_connection is None or self._socket is None:
            return 0
        if self._local_addr is None:
            return 0

        # 移行後は旧ソケットも維持し、旧パスからの NEW_CONNECTION_ID や
        # ACK を受け取れるようにする
        sockets = [self._socket]
        sockets.extend(old_socket for old_socket, _ in self._retired_sockets)
        results = await recv_datagrams_any(sockets, timeout)
        if not results:
            return 0

        received = 0
        for data, raw_remote, sock in results:
            received += self._deliver_received(sock, data, raw_remote)

        # 受信済みのソケットから読み切れる分をまとめて読む
        for sock in {sock for _, _, sock in results}:
            while True:
                try:
                    data, raw_remote = sock.recvfrom(65535)
                except BlockingIOError, InterruptedError:
                    break
                received += self._deliver_received(sock, data, raw_remote)
        return received

    def _deliver_received(
        self, sock: socket.socket, data: bytes, raw_remote: tuple[Any, ...]
    ) -> int:
        """受信した 1 パケットを ngtcp2 に渡す

        ソケットごとのローカルアドレスを使う。旧ソケット由来のパケットは
        移行前のパスとして渡し、ngtcp2 に旧パスからの受信として扱わせる。

        Returns:
            処理したパケット数 (常に 1)
        """
        if self._quic_connection is None:
            return 0
        local = self._local_addr_for_socket(sock)
        if local is None:
            return 0
        remote = self._normalize_addr(raw_remote)
        self._quic_connection.receive(data, local, remote)
        return 1

    def _local_addr_for_socket(self, sock: socket.socket) -> tuple[str, int] | None:
        """ソケットに対応するローカルアドレスを返す"""
        if sock is self._socket:
            return self._local_addr
        for old_socket, old_local in self._retired_sockets:
            if old_socket is sock:
                return old_local
        return None

    def _timeout_seconds(self) -> float:
        """QUIC の次のタイムアウトまでの秒数を返す

        タイマーが無い場合は受信待ちの上限 (0.1 秒) を返す。
        """
        if self._quic_connection is None:
            return 0.1
        return client_timeout_seconds(self._quic_connection.get_timeout())

    def _setup_http3_streams(self) -> None:
        """HTTP/3 制御ストリームを設定する"""
        if self._quic_connection is None or self._http3_connection is None:
            return

        if self._control_stream_id < 0:
            (
                self._control_stream_id,
                encoder_stream_id,
                decoder_stream_id,
            ) = open_http3_uni_streams(self._quic_connection)
            bind_http3_uni_streams(
                self._http3_connection,
                self._control_stream_id,
                encoder_stream_id,
                decoder_stream_id,
            )

    async def connect(self, timeout: float = 10.0) -> None:
        """サーバーに接続する

        候補ごとに試行し、各試行は deadline ベースで bounded に動作する。
        成功時は例外なしで復帰し、失敗時は具体例外で理由を通知する
        (h3 / h2 対称の例外送出型)。

        Args:
            timeout: 各候補への試行の打ち切り秒数。候補ごとに適用される
                ため、合計は候補数倍になり得る。0 以下では即座に
                ConnectTimeoutError を送出する

        Raises:
            RuntimeError: close() を挟まずに、接続済み・接続中、または前回の
                接続に使った transport (StreamWriter / ソケット) が残っている
                インスタンスへ再度 connect() を呼んだ場合 (close() が完了した
                後は再度接続できる)
            ConnectTimeoutError: 待機中にハンドシェイク完了イベントが届かず
                deadline に達した場合
            ConnectFailedError: 名前解決に失敗した場合
            QuicConnectionError: 待機中に QUIC の接続が終了した場合
            QuicHandshakeError: ハンドシェイク完了前に接続が終了した場合
                (TLS 由来とみなす)
        """
        # ピアのセッション終了を run() が観測すると _connected は False に
        # なるが transport は残る。その状態での再入も拒否する (close() が
        # transport を破棄してから戻るため、close() の後は再入できる)
        if self._connected or self._connecting or self._socket is not None:
            raise RuntimeError("connect() has already been called")

        self._connecting = True
        self._terminal_error = None
        try:
            if timeout <= 0:
                raise ConnectTimeoutError(
                    f"QUIC handshake did not complete within {timeout} seconds"
                )
            quic_config = quic_low.Config()
            quic_config.alpn_protocols = ["h3"]
            quic_config.idle_timeout_ns = self._idle_timeout_ns
            quic_config.verify_peer = self._verify_peer
            quic_config.server_name = self._host
            if self._ca_file is not None:
                quic_config.ca_file = self._ca_file
            if self._verify_callback is not None:
                quic_config.verify_callback = self._verify_callback

            http3_config = http3_low.Config()
            http3_config.is_server = False

            # 名前解決は Python 側で非同期に行い、family 順の候補列を作る。
            # C++ 側には数値 IP を渡し、ソケット family との食い違いを避ける
            try:
                candidates = await resolve_remote(self._host, self._port)
            except OSError as exc:
                raise ConnectFailedError(
                    f"failed to resolve {self._host}:{self._port}: {exc}"
                ) from exc
            if not candidates:
                raise ConnectTimeoutError(
                    f"QUIC handshake did not complete within {timeout} seconds"
                )

            # 候補ごとに試す (逐次フォールバック)。各試行は timeout 全体で
            # 駆動する (先頭候補の無応答で予算を使い切ると次候補へ進めない
            # ため、予算は分割しない)。応答なしのタイムアウト失敗時のみ次候補
            # へ進み、明示失敗は即座に送出する
            loop = asyncio.get_running_loop()
            last_error: ConnectTimeoutError | None = None
            for family, ip in candidates:
                try:
                    await self._connect_one(
                        family, ip, quic_config, http3_config, timeout, loop.time() + timeout
                    )
                    return
                except ConnectTimeoutError as exc:
                    last_error = exc
                    await self._abandon_attempt()
                    continue
            if last_error is not None:
                raise last_error
            raise ConnectTimeoutError(f"QUIC handshake did not complete within {timeout} seconds")

        except BaseException:
            # キャンセル (asyncio.wait_for のタイムアウト等) でも開いた
            # transport を残さない。残すと再入ガードに塞がれて再試行できない
            await self._abandon_attempt()
            raise
        finally:
            self._connecting = False

    async def _abandon_attempt(self) -> None:
        """失敗試行の後始末をして次候補に備える

        ソケットを閉じて参照を破棄する。制御ストリーム ID も戻し、次試行
        の _setup_http3_streams が再設定するようにする。
        """
        if self._socket is not None:
            self._socket.close()
            self._socket = None
        self._quic_connection = None
        self._http3_connection = None
        self._local_addr = None
        self._remote_addr = None
        self._control_stream_id = -1
        self._running = False
        self._connected = False

    async def _connect_one(
        self,
        family: socket.AddressFamily,
        ip: str,
        quic_config: quic_low.Config,
        http3_config: http3_low.Config,
        timeout: float,
        deadline: float,
    ) -> None:
        """単一候補への接続を試みる。失敗時は具体例外を送出する

        Args:
            family: ソケット family
            ip: 接続先の数値 IP (TLS 検証には元のホスト名を使う)
            quic_config: QUIC 設定 (family 非依存のため呼び出し側で生成)
            http3_config: HTTP/3 設定 (同上)
            timeout: 打ち切り秒数 (メッセージ用)
            deadline: 打ち切り時刻
        """
        loop = asyncio.get_running_loop()
        try:
            self._socket = socket.socket(family, socket.SOCK_DGRAM)
            self._socket.setblocking(False)
            self._socket.bind(("::", 0) if family == socket.AF_INET6 else ("0.0.0.0", 0))
            self._local_addr = self._normalize_addr(self._socket.getsockname())
            self._remote_addr = (ip, self._port)

            try:
                self._quic_connection = quic_low.Connection.create_client(
                    quic_config,
                    self._local_addr,
                    (ip, self._port),
                )
                self._http3_connection = http3_low.Connection.create_client(http3_config)
            except RuntimeError as exc:
                # 生成自体の失敗は QUIC 層の接続例外に寄せる (アドレス解決
                # 失敗などの TLS ハンドシェイク前段の失敗。内部生成 Config は
                # 固定値のため、実質的にはアドレス起因である)
                raise QuicConnectionError(
                    0, f"failed to create QUIC client connection: {exc}"
                ) from exc

            await self._send_pending()
            self._running = True

            while self._running and loop.time() < deadline:
                await self._receive()

                while True:
                    quic_event = self._quic_connection.next_event()
                    if quic_event is None:
                        break

                    if quic_event.type == quic_low.EventType.HANDSHAKE_COMPLETED:
                        self._connected = True
                        self._setup_http3_streams()
                        await self._send_pending()
                        return

                    elif quic_event.type == quic_low.EventType.CONNECTION_CLOSED:
                        self._running = False
                        raise QuicHandshakeError("QUIC handshake failed before completion")

                await self._send_pending()
                # 損失検出タイマーを駆動する (h3 の connect と同形)。送受信だけでは
                # 再送が起きず、1 パケットのロスで確立が止まる
                quic_timeout = self._quic_connection.get_timeout()
                if quic_timeout is not None and quic_timeout <= 0:
                    self._quic_connection.handle_timeout()
                await asyncio.sleep(0.01)

            self._running = False
            raise ConnectTimeoutError(f"QUIC handshake did not complete within {timeout} seconds")
        except TimeoutError as exc:
            # 現状 try 内で wait_for を使うのは _receive のみであり、そこは
            # 吸収済みである。将来の経路追加に備え、漏れた TimeoutError は
            # deadline 到達として明示的に受ける (h3 と同形)
            self._running = False
            self._connected = False
            if self._socket is not None:
                self._socket.close()
                self._socket = None
            raise ConnectTimeoutError(
                f"QUIC handshake did not complete within {timeout} seconds"
            ) from exc
        except (OSError, WebTransportError) as exc:
            # 確立中の素の OSError (DNS 失敗・sendto 失敗等) は QUIC 層の
            # 接続例外に寄せて具体例外の契約を保つ。参照の破棄は
            # _abandon_attempt と同形に行い、完全な切断は呼び出し側の
            # close() が担う
            await self._abandon_attempt()
            if isinstance(exc, WebTransportError):
                raise
            raise connection_error(
                self._quic_connection, f"connection failed during establishment: {exc}"
            ) from exc

    async def request(
        self,
        method: str,
        path: str,
        headers: list[tuple[str, str]] | None = None,
        body: bytes | None = None,
    ) -> int:
        """HTTP リクエストを送信する

        ヘッダー送信からリクエスト終端までを一連で行う。ボディの有無に
        かかわらず send_data(..., fin=True) でストリームを終端するため、
        呼び出し後に同じストリームへ send_data しても送出されない。HTTP/3 に
        HTTP/2 の END_STREAM フラグは無く、終端は fin (NGHTTP3_DATA_FLAG_EOF)
        で表現する (RFC 9114 Appendix A.2)。

        分割送りが必要な場合は低レベル Connection.submit_request / send_data を
        使う。状態が利用者の手元にある Sans-IO 層の方が分割送りに向く。

        Args:
            method: HTTP メソッド
            path: リクエストパス
            headers: 追加のヘッダー
            body: リクエストボディ。 None のときは空ボディで終端する

        Returns:
            ストリーム ID。未接続の場合、ストリームを開けなかった場合 (同時
            ストリーム数の上限到達・ハンドシェイク未完了・接続クローズ直後)、
            リクエストの登録に失敗した場合は -1。登録に失敗した場合は開設済みの
            QUIC ストリームをリセットしてから -1 を返す (リセットの送出は
            `run()` の送信ループに委ねられる)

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

        if self._quic_connection is None or self._http3_connection is None:
            return -1

        self._setup_http3_streams()

        stream_id = self._quic_connection.open_stream(True)
        if stream_id < 0:
            return -1

        request_headers: list[tuple[str, str]] = [
            (":method", method),
            (":path", path),
            (":scheme", "https"),
            (":authority", self._host),
        ]
        if headers is not None:
            request_headers.extend(headers)

        if not self._http3_connection.submit_request(stream_id, request_headers):
            # 開設済みの QUIC ストリームを低レベル層でリセットする。登録に
            # 失敗したままだとローカルのストリーム状態が接続終了まで open の
            # まま残る (h3.Client.open_stream の登録失敗時と同じ形)。
            # Http3Connection.close_stream は nghttp3 に既存ストリームの終了を
            # 伝える API であり、nghttp3 がストリームを作る前に失敗する経路
            # (GOAWAY 受信・QPACK 未バインド) では通知すべき相手がいないため
            # 使わない
            self._quic_connection.reset_stream(stream_id, 0)
            return -1

        payload = b"" if body is None else body
        await self.send_data(stream_id, payload, fin=True)
        return stream_id

    async def send_data(self, stream_id: int, data: bytes, fin: bool = False) -> None:
        """ストリームにデータを送信する

        Client.request は呼び出し時にストリームを終端するため、request が
        返した stream_id への追加送信は送出されない。チャンク送信が必要な
        場合は低レベル Connection.submit_request / send_data を使う。

        Args:
            stream_id: ストリーム ID
            data: 送信データ
            fin: ストリームを終了するか

        Raises:
            ValueError: 接続済みで data が 1 MiB 超の場合
        """
        if self._http3_connection is None:
            return

        self._http3_connection.send_data(stream_id, data, fin)
        await self._send_pending()

    async def reset_stream(self, stream_id: int, error_code: int = 0) -> None:
        """ストリームをリセットする (QUIC RESET_STREAM + nghttp3 通知)

        Args:
            stream_id: ストリーム ID
            error_code: エラーコード
        """
        if self._quic_connection is not None:
            self._quic_connection.reset_stream(stream_id, error_code)
        if self._http3_connection is not None:
            self._http3_connection.reset_stream(stream_id, error_code)
        await self._send_pending()

    async def run(self) -> None:
        """メインループを実行する

        接続が終了するまでブロックする。接続がエラーで終了した場合は、
        その原因を表す例外を送出して終了する (正常終了とローカルからの
        close() では送出しない)。
        """
        if self._quic_connection is None or self._http3_connection is None:
            raise RuntimeError("client is not connected")

        while self._running:
            received = await self._receive(self._wait)

            # 受信 FIN が立った双方向ストリーム (STREAM_END 通知用)
            finished_streams: list[int] = []
            # ピア起点のリセットの通知待ち (到着順)。QUIC イベントの drain で
            # 検出しても、アプリへの通知は同一バッチの HTTP/3 イベント drain を
            # 終えるまで保留する
            pending_resets: list[tuple[int, int]] = []

            while True:
                quic_event = self._quic_connection.next_event()
                if quic_event is None:
                    break

                if quic_event.type == quic_low.EventType.STREAM_DATA:
                    self._http3_connection.receive_stream_data(
                        quic_event.stream_id,
                        quic_event.data,
                        quic_event.fin,
                    )
                    # nghttp3_conn_close_stream は大きな応答受信中に
                    # 残りの DATA イベントを落とすことがあるため使わない。
                    # QUIC の FIN をストリーム終端の合図として使う。
                    if quic_event.fin and quic_event.stream_id % 4 in (0, 1):
                        finished_streams.append(quic_event.stream_id)
                elif quic_event.type == quic_low.EventType.STREAM_RESET:
                    # ピアのリセットを nghttp3 へ転送する。転送しないと受信
                    # 途中のヘッダーブロックが接続終了まで残る。reset_stream は
                    # ResetStream を push するため使わない (アプリ起点の
                    # リセットとして扱われ、こちらから RESET_STREAM を送出する)
                    self._http3_connection.shutdown_stream_read(quic_event.stream_id)
                    # アプリへの通知は保留する。同一バッチに完備した HEADERS を
                    # 含む STREAM_DATA が並ぶ場合、先に到着した HEADERS / DATA の
                    # 通知より後にリセットを通知するため (同一バッチでは
                    # next_event が返す順序がワイヤの到着順になる。ngtcp2 が受信した
                    # フレーム順にイベントを積む実装に依存する)
                    pending_resets.append((quic_event.stream_id, quic_event.error_code))
                elif quic_event.type == quic_low.EventType.STOP_SENDING:
                    # ピアの送信停止要求を nghttp3 へ転送する。転送しないと
                    # nghttp3 は書き込み側を生存とみなし、送信データを返し続ける
                    # (RFC 9000 Section 3.5 は Ready / Send 状態での RESET_STREAM
                    # 送出を MUST、Data Sent 状態での延期を MAY と定め、ngtcp2 は
                    # 未 ACK の送信データが残っていれば自動送出する)。
                    # 読み取り側を閉じる shutdown_stream_read とは逆方向であり、
                    # 読み取り側の終端とは独立して扱う
                    self._http3_connection.shutdown_stream_write(quic_event.stream_id)
                elif quic_event.type == quic_low.EventType.CONNECTION_CLOSED:
                    self._running = False
                    self._connected = False
                    # エラーで終了した場合は run() の終端で例外にする
                    # (正常終了では None のまま)
                    self._terminal_error = quic_terminal_error(
                        self._quic_connection,
                        quic_event.error_code,
                        quic_event.reason,
                    )

            while True:
                http3_event = self._http3_connection.next_event()
                if http3_event is None:
                    break

                if http3_event.type == http3_low.EventType.HEADERS:
                    if self._on_headers is not None:
                        await self._on_headers(http3_event.stream_id, http3_event.headers)

                elif http3_event.type == http3_low.EventType.DATA:
                    if self._on_data is not None:
                        await self._on_data(http3_event.stream_id, http3_event.data)

                # STREAM_END イベント (ヘッダー終端などで低レベルが発火する
                # 終端検知) はここでは消費しない: on_stream_end は受信した
                # QUIC FIN (finished_streams) の単一経路で通知する。ヘッダー
                # と FIN が同一の QUIC STREAM_DATA として届くと両経路で
                # 通知され 2 回呼ばれるため (RFC 9114 Section 4.1 の
                # メッセージフレーミングと Section 6 のフレーム境界と
                # QUIC STREAM_DATA 境界の独立性により、1 チャンクで
                # 届くのは正当なワイヤパターン。実ブラウザ等が送り得る)。
                # 低レベルの STREAM_END イベント (ヘッダー終端の終端検知) は
                # 低レベル API の契約としてそのまま維持される

                elif http3_event.type == http3_low.EventType.ERROR:
                    # HTTP/3 プロトコルエラー。QUIC CONNECTION_CLOSE に載せる
                    # error_code を後段の _close_on_h3_error で使うため記録する
                    self._h3_error_code = http3_event.error_code
                    self._h3_error_message = http3_event.error_message
                    # run() の終端で送出する例外としても記録する
                    self._terminal_error = Http3ConnectionError(
                        http3_event.error_code, http3_event.error_message
                    )
                    if self._on_connection_error is not None:
                        await self._on_connection_error(
                            http3_event.error_code,
                            http3_event.error_message,
                        )

                elif http3_event.type == http3_low.EventType.RESET_STREAM:
                    self._quic_connection.reset_stream(
                        http3_event.stream_id,
                        http3_event.error_code,
                    )

                elif http3_event.type == http3_low.EventType.STOP_SENDING:
                    self._quic_connection.stop_sending(
                        http3_event.stream_id,
                        http3_event.error_code,
                    )

            # 保留したピア起点のリセットを到着順に通知する。先に到着した
            # HEADERS / DATA の通知の後、on_stream_end の通知より前に出す
            # (リセットと on_stream_end の相対順序は現状維持)
            if self._on_stream_reset is not None:
                for stream_id, error_code in pending_resets:
                    await self._on_stream_reset(stream_id, error_code)

            # HTTP/3 の DATA を処理したあとに STREAM_END を通知する
            if self._on_stream_end is not None:
                for stream_id in finished_streams:
                    await self._on_stream_end(stream_id)

            sent = await self._send_pending()

            timeout = self._quic_connection.get_timeout()
            if timeout is not None and timeout <= 0:
                self._quic_connection.handle_timeout()
                # タイマー処理で再送や ACK が積まれた可能性があるため
                # もう一度送信待ちを掃く
                sent += await self._send_pending()
            # 受信待ちは次のタイマー期限に合わせる。期限までに受信が
            # 無ければ戻ってタイマーを処理する
            self._wait = self._timeout_seconds()

            # HTTP/3 層のプロトコルエラーで低レベルが自主クローズしたとき、
            # QUIC の CONNECTION_CLOSED イベントは発火しないため、
            # is_closed() を確認して QUIC 層に CONNECTION_CLOSE を送出しつつ
            # run() を終了する。H3 が閉じていれば必ず run を止めるため、
            # QUIC 側の状態は close() 呼び出し可否の判定にだけ使う
            if self._http3_connection.is_closed():
                await self._close_on_h3_error()

            # 待機は _receive 側の受信待ちに任せる。ここで重ねて sleep
            # すると、受信のたびに期限ぶんの遅延が積み上がり、RTT の
            # 過大評価 (pacing / PTO の過大化) を招く。受信も送信も無く
            # 即座に戻ってきた場合だけ他のタスクへ 1 回譲る
            if received == 0 and sent == 0:
                await asyncio.sleep(0)

        # 接続がエラーで終了した場合は、その原因を送出する
        if self._terminal_error is not None:
            raise self._terminal_error

    def initiate_key_update(self) -> bool:
        """TLS 鍵更新 (RFC 9001 Section 6) を開始する

        ハンドシェイク完了前や `HANDSHAKE_CONFIRMED` 未成立の場合は False を
        返す。鍵更新の確認 (ピアからの応答) 前に連続して呼ぶと 2 回目は
        False になる (RFC 9001 Section 6.1 の MUST)。実際の鍵の切り替えは
        以後に送信するパケットで行われる。また、前回の鍵更新の確認後は、
        現在の鍵で送信したパケットが ACK されるまで False になる
        (RFC 9001 Section 6.1)。

        Returns:
            鍵更新を開始できた場合は True
        """
        if self._quic_connection is None:
            return False

        return self._quic_connection.initiate_key_update()

    async def migrate(self) -> bool:
        """ローカル UDP ソケットを差し替えてコネクションマイグレーションを開始する

        `quic.Client.migrate` と同じ手順。接続と上位層 (HTTP/3 / WebTransport)
        の状態は維持したまま、送受信に使うソケットとアドレスだけを差し替える。
        サーバー側は DCID で接続を照合してアドレスキーを張り替える
        (RFC 9000 Section 9)。

        Returns:
            マイグレーション開始に成功した場合は True
        """
        if self._quic_connection is None:
            return False

        # 現接続と同一 family で新ソケットを作る。リモートは接続時の数値
        # IP を使い回し、再解決しない
        if self._socket is not None:
            family = self._socket.family
        elif self._remote_addr is not None and ":" in self._remote_addr[0]:
            family = socket.AF_INET6
        else:
            family = socket.AF_INET
        new_socket = socket.socket(family, socket.SOCK_DGRAM)
        new_socket.setblocking(False)
        new_socket.bind(("::", 0) if family == socket.AF_INET6 else ("0.0.0.0", 0))
        new_local = self._normalize_addr(new_socket.getsockname())
        remote = self._remote_addr if self._remote_addr is not None else (self._host, self._port)

        if not self._quic_connection.initiate_migration(new_local, remote):
            new_socket.close()
            return False

        old_socket = self._socket
        old_local_addr = self._local_addr
        self._socket = new_socket
        self._local_addr = new_local

        if old_socket is not None and old_local_addr is not None:
            # 旧ソケットは閉じずに保持する。サーバーは経路検証が完了するまで
            # 旧パスへ送ることがあり、旧パス宛の NEW_CONNECTION_ID を取り
            # こぼすと CID の補充が止まって移行が完了しないため
            self._retired_sockets.append((old_socket, old_local_addr))

        await self._send_pending()
        return True

    async def close(self) -> None:
        """接続を閉じる

        CONNECTION_CLOSE の送出に失敗してもソケットのクローズは必ず実行する
        (ファイルディスクリプタの解放を GC に委ねない)。送出失敗は warning
        ログに落とし、OSError 以外の例外 (キャンセル等) は伝播させたまま
        ソケットだけは閉じる。
        """
        self._running = False
        self._connected = False

        try:
            if self._quic_connection is not None:
                self._quic_connection.close()
                try:
                    await self._send_pending()
                except OSError as exc:
                    logger.warning("failed to send connection close: %s", exc)
        finally:
            # 予期しない例外が発生しても socket クローズは必ず実行する
            # (FD リークを防ぐ)。ここへ届くのは、_send_pending() の OSError
            # 以外の例外 (await 中のキャンセル等) と _quic_connection.close()
            # の例外である
            if self._socket is not None:
                self._socket.close()
                self._socket = None
            # 移行で保持した旧ソケットもここで回収する (FD リークを防ぐ)
            for old_socket, _ in self._retired_sockets:
                old_socket.close()
            self._retired_sockets.clear()

    async def __aenter__(self) -> Self:
        """非同期コンテキストマネージャーのエントリーポイント"""
        await self.connect()
        return self

    async def __aexit__(self, exc_type, exc_val, exc_tb) -> None:
        """非同期コンテキストマネージャーの終了処理"""
        await self.close()
