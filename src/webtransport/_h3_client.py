"""WebTransport over HTTP/3 クライアント

asyncio と UDP を使用した高レベル WebTransport クライアント実装。
"""

import asyncio
import socket
from typing import TYPE_CHECKING, Any, Self

from webtransport import h3 as h3_low
from webtransport import quic
from webtransport._h3_uni_streams import bind_http3_uni_streams, open_http3_uni_streams
from webtransport._udp_socket import (
    client_timeout_seconds,
    normalize_addr,
    recv_datagrams_any,
    resolve_remote,
    send_pending_packets,
)
from webtransport._wt_url import parse_wt_url
from webtransport.exceptions import (
    ConnectFailedError,
    ConnectTimeoutError,
    WebTransportError,
)
from webtransport.h3._error_codes import deliver_stream_reset_error_code
from webtransport.h3._transport_params import meets_transport_param_requirements
from webtransport.h3.exceptions import (
    WebTransportProtocolError,
    WebTransportSessionClosedError,
    WebTransportSessionRejectedError,
)
from webtransport.http3.exceptions import Http3ErrorCode
from webtransport.quic.exceptions import (
    QuicConnectionError,
    QuicHandshakeError,
    connection_error,
    quic_terminal_error,
)

if TYPE_CHECKING:
    from collections.abc import Awaitable, Callable
    from typing import Literal


# リセット前の送信待ち掃き出しで pacing の期限を待つ上限 (ナノ秒)。
# これを超える期限 (PTO など) は送信待ちではないため待たない
_PACING_WAIT_LIMIT_NS = 10_000_000


class Client:
    """WebTransport over HTTP/3 クライアント

    asyncio を使用した非同期 WebTransport クライアント。

    Usage:
        client = Client(url="https://localhost:4433/webtransport")
        await client.connect()
        await client.send_datagram(b"Hello")
        await client.close()

        # または
        async with Client(url="https://localhost:4433/webtransport") as client:
            await client.send_datagram(b"Hello")
    """

    def __init__(
        self,
        url: str,
        verify_peer: bool = True,
        origin: str = "",
        idle_timeout_ns: int = 30_000_000_000,
        ca_file: str | None = None,
        verify_callback: Callable[[list[bytes]], bool] | None = None,
        quic_config: quic.Config | None = None,
        close_wait_timeout: float = 3.0,
    ) -> None:
        """クライアントを初期化する

        Args:
            url: WebTransport エンドポイント URL
            verify_peer: サーバー証明書を検証するかどうか
            origin: Origin ヘッダー値 (空なら付与しない)
            idle_timeout_ns: アイドルタイムアウト (ナノ秒)
            ca_file: CA 証明書ファイルパス
            verify_callback: ピア証明書検証コールバック
            quic_config: QUIC 設定。省略時は既定値。alpn_protocols /
                idle_timeout_ns / verify_peer / server_name はコンストラクタ
                引数の値で接続時に上書きされる。enable_datagram /
                enable_reset_stream_at を無効化すると WebTransport の要件を
                満たさないピアを作れる (テスト用)
            close_wait_timeout: close() 時に CONNECT ストリームのピア側
                終了を待つ上限 (秒)。0 以下では待たない
        """
        self._url = url
        self._verify_peer = verify_peer
        self._origin = origin
        self._idle_timeout_ns = idle_timeout_ns
        self._ca_file = ca_file
        self._verify_callback = verify_callback
        self._user_quic_config = quic_config
        self._close_wait_timeout = close_wait_timeout
        self._host, self._port, self._path = self._parse_url(url)

        self._quic_connection: quic.Connection | None = None
        self._webtransport_session: h3_low.Session | None = None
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
        self._session_id = -1
        self._connected = False
        # connect() 実行中フラグ (実行中の再入を拒否する)
        self._connecting = False
        # 接続またはセッションがエラーで終了した場合の原因 (run() が送出する)
        self._terminal_error: WebTransportError | None = None
        # connect() が SESSION_READY を消費したときの引き継ぎバッファ。
        # run() のイベントループ開始時に先に処理し、コールバック登録の
        # 順序に依存せず on_session_ready を発火させる
        self._pending_session_ready: int | None = None
        # close() の待機対象セッション ID。待機中のみ設定される
        self._close_wait_session_id: int | None = None
        # 観測済みのピア側終了 CONNECT ストリーム ID 集合 (FIN / RESET)
        self._peer_closed_session_ids: set[int] = set()
        # 直近の close() の待機結果
        self._close_wait_result: Literal["peer-closed", "timeout", "skipped", "none"] = "none"
        # 受信待ちの上限 (秒)。run() が QUIC のタイマー期限に合わせて更新する
        self._wait = 0.1

        self._on_session_ready: Callable[[int], Awaitable[None]] | None = None
        self._on_session_closed: Callable[[int], Awaitable[None]] | None = None
        self._on_stream_data: Callable[[int, bytes], Awaitable[None]] | None = None
        self._on_stream_reset: Callable[[int, int | None], Awaitable[None]] | None = None
        self._on_stop_sending: Callable[[int, int | None], Awaitable[None]] | None = None
        self._on_datagram: Callable[[bytes], Awaitable[None]] | None = None
        self._on_goaway: Callable[[int], Awaitable[None]] | None = None
        # GOAWAY を受信済みかどうか (初回のみ通知するためのフラグ)
        self._goaway_notified = False

    @property
    def url(self) -> str:
        """接続先 URL"""
        return self._url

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
        """WebTransport セッションが確立しているかどうか"""
        return self._connected

    @property
    def session_id(self) -> int:
        """セッション ID"""
        return self._session_id

    def on_session_ready(
        self,
        callback: Callable[[int], Awaitable[None]],
    ) -> None:
        """セッション確立時のコールバックを設定する

        Args:
            callback: async def callback(session_id: int) -> None
        """
        self._on_session_ready = callback

    def on_session_closed(
        self,
        callback: Callable[[int], Awaitable[None]],
    ) -> None:
        """セッション終了時のコールバックを設定する

        Args:
            callback: async def callback(session_id: int) -> None
        """
        self._on_session_closed = callback

    def on_goaway(
        self,
        callback: Callable[[int], Awaitable[None]],
    ) -> None:
        """GOAWAY 受信時のコールバックを設定する

        GOAWAY は graceful shutdown の通知であり、接続もセッションも継続する
        (draft-ietf-webtrans-http3-17 Section 4.7)。初回受信でのみ発火し、
        2 回目以降は GOAWAY ID の異同を問わず発火しない。登録前に受信した
        GOAWAY は通知しない。

        Args:
            callback: async def callback(goaway_id: int) -> None
        """
        self._on_goaway = callback

    def on_stream_data(
        self,
        callback: Callable[[int, bytes], Awaitable[None]],
    ) -> None:
        """ストリームデータ受信時のコールバックを設定する

        Args:
            callback: async def callback(stream_id: int, data: bytes) -> None
        """
        self._on_stream_data = callback

    def on_stream_reset(
        self,
        callback: Callable[[int, int | None], Awaitable[None]],
    ) -> None:
        """ストリームリセット受信時のコールバックを設定する

        error_code はデータストリームでは WT_APPLICATION_ERROR レンジの
        ワイヤコードを unsigned 32-bit のアプリコードへ逆変換して渡す
        (draft-ietf-webtrans-http3-17 Section 4.4 の unchanged はアプリコードの
        end-to-end 保存を指すと解釈する)。レンジ外、またはレンジ内の予約済み
        コードポイントの場合は None (アプリエラーコードなし)。CONNECT
        ストリームのリセットは HTTP/3 エラーコード空間のまま渡す。

        Args:
            callback: async def callback(stream_id: int, error_code: int | None) -> None
        """
        self._on_stream_reset = callback

    def on_stop_sending(
        self,
        callback: Callable[[int, int | None], Awaitable[None]],
    ) -> None:
        """ピアの送信停止要求 (STOP_SENDING) 受信時のコールバックを設定する

        WebTransport のデータストリームのみが対象である。セッション ID を
        解決できないストリーム (CONNECT ストリーム・WebTransport 以外の
        ストリーム) では通知しない。

        受信すると nghttp3 へ書き込み側の終了を伝え、以後そのストリームへの
        送信は行われない。受信方向は生存したままである (ピアが送信を続ける
        データは on_stream_data で届き続ける)。QUIC の RESET_STREAM 送出は
        ngtcp2 が行う (RFC 9000 Section 3.5)。

        error_code はデータストリームでは WT_APPLICATION_ERROR レンジの
        ワイヤコードを unsigned 32-bit のアプリコードへ逆変換して渡す
        (draft-ietf-webtrans-http3-17 Section 4.4)。レンジ外、またはレンジ内の
        予約済みコードポイントの場合は None (アプリエラーコードなし)。

        Args:
            callback: async def callback(stream_id: int, error_code: int | None) -> None
        """
        self._on_stop_sending = callback

    def on_datagram(
        self,
        callback: Callable[[bytes], Awaitable[None]],
    ) -> None:
        """データグラム受信時のコールバックを設定する

        不正なセッション ID (QUIC ストリーム ID 範囲外) のデータグラムは
        `on_datagram` に渡らず、接続が H3_ID_ERROR で閉じられる
        (draft-ietf-webtrans-http3-17 Section 4 の MUST)。終了した・一度も
        確立されていないセッション ID 宛のデータグラムは破棄される
        (実装ポリシー)。

        Args:
            callback: async def callback(data: bytes) -> None
        """
        self._on_datagram = callback

    def _parse_url(self, url: str) -> tuple[str, int, str]:
        """URL をパースする (実装は _wt_url に集約)"""
        return parse_wt_url(url)

    # 実装は _udp_socket.normalize_addr に集約する (self を使わないため staticmethod)
    _normalize_addr = staticmethod(normalize_addr)

    async def _send_pending(self) -> int:
        """送信待ちデータを送出できるだけ送出する

        send() は輻輳ウィンドウの枯渇・フロー制御・送信待ちの解消のいずれかで
        必ず None を返すため、None まで drain しても戻ってこなくならない。

        Returns:
            送信したパケット数
        """
        if self._quic_connection is None:
            return 0
        if self._webtransport_session is None:
            return 0
        if self._socket is None:
            return 0

        for stream_id, stream_data, fin in self._webtransport_session.get_streams_to_send():
            # 上位層が組み立てたワイヤデータは入力サイズの検査対象外
            self._quic_connection._send_stream_data_unchecked(stream_id, stream_data, fin)

        for datagram in self._webtransport_session.get_datagrams_to_send():
            # 上位層が組み立てたワイヤデータは入力サイズの検査対象外
            self._quic_connection._send_datagram_unchecked(datagram)

        return await send_pending_packets(
            self._socket,
            self._quic_connection,
            self._remote_addr,
            self._host,
            self._port,
        )

    async def _send_pending_before_reset(self, stream_id: int) -> None:
        """リセット前に送信待ちの WT ヘッダーを QUIC 層へ書き出す

        ngtcp2 の send() は pacing の期限が来るまでパケットを返さないため、
        期限待ちを挟まずに空振りすると WT ヘッダーが QUIC 層へ書き出されない
        ままリセットで破棄され、RESET_STREAM_AT の Reliable Size が 0 になる。
        QUIC 層の送信待ちから当該ストリームのデータが消えるまで、pacing の
        期限が近い場合だけ待って再試行する (PTO などの遠い期限は待たない)。
        """
        if self._quic_connection is None:
            return
        for _ in range(8):
            await self._send_pending()
            if not self._quic_connection.has_pending_stream_data(stream_id):
                return
            timeout_ns = self._quic_connection.get_timeout()
            # 期限なし、または pacing と考えられない遠い期限は待たない
            if timeout_ns is None or timeout_ns > _PACING_WAIT_LIMIT_NS:
                return
            if timeout_ns > 0:
                await asyncio.sleep(timeout_ns / 1e9)
            else:
                self._quic_connection.handle_timeout()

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

    def _setup_streams(self) -> None:
        """HTTP/3 制御ストリームを設定する"""
        if self._quic_connection is None or self._webtransport_session is None:
            return

        control_stream_id, encoder_stream_id, decoder_stream_id = open_http3_uni_streams(
            self._quic_connection
        )
        bind_http3_uni_streams(
            self._webtransport_session,
            control_stream_id,
            encoder_stream_id,
            decoder_stream_id,
        )

    async def connect(self, timeout: float = 10.0) -> None:
        """WebTransport セッションを確立する

        候補ごとに試行し、各試行は deadline ベースで bounded に動作する。
        成功時は例外なしで復帰し、失敗時は具体例外で理由を通知する。

        Args:
            timeout: 各候補への試行の打ち切り秒数。候補ごとに適用される
                ため、合計は候補数倍になり得る。HANDSHAKE 完了待ち /
                SETTINGS 受信待ち / 2xx 応答待ちの全ループが試行内の同一
                deadline を参照する。0 以下では即座に ConnectTimeoutError
                を送出する

        Raises:
            RuntimeError: close() を挟まずに、接続済み・接続中、または前回の
                接続に使った transport (StreamWriter / ソケット) が残っている
                インスタンスへ再度 connect() を呼んだ場合 (close() が完了した
                後は再度接続できる)
            ConnectTimeoutError: 待機中に成否を決めるイベントが届かず
                deadline に達した場合
            ConnectFailedError: 名前解決に失敗した場合
            QuicConnectionError: 待機中に QUIC の接続が終了した場合
            QuicHandshakeError: TLS ハンドシェイクが失敗した場合
            WebTransportProtocolError: 対向の transport parameter が
                WebTransport の要件を満たさない場合
            WebTransportSessionRejectedError: 非 2xx 応答でセッションが
                拒否された場合
            WebTransportSessionClosedError: 応答前にセッションが終了した場合
        """
        # ピアのセッション終了を run() が観測すると _connected は False に
        # なるが transport は残る。QUIC の接続断では _connected は True の
        # まま transport だけが残る。どちらの状態でも再入は拒否する
        # (close() が transport を破棄してから戻るため、close() の後は再入できる)
        if self._connected or self._connecting or self._socket is not None:
            raise RuntimeError("connect() has already been called")

        self._connecting = True
        self._terminal_error = None
        try:
            if timeout <= 0:
                raise ConnectTimeoutError("connection attempt timed out immediately")

            self._peer_closed_session_ids.clear()
            self._close_wait_result = "none"
            # 試行ごとに GOAWAY の通知状態を戻す (再接続後に再度通知するため)
            self._goaway_notified = False

            quic_config = (
                self._user_quic_config if self._user_quic_config is not None else quic.Config()
            )
            quic_config.alpn_protocols = ["h3"]
            quic_config.idle_timeout_ns = self._idle_timeout_ns
            quic_config.verify_peer = self._verify_peer
            quic_config.server_name = self._host
            if self._ca_file is not None:
                quic_config.ca_file = self._ca_file
            if self._verify_callback is not None:
                quic_config.verify_callback = self._verify_callback

            webtransport_config = h3_low.Config()
            webtransport_config.is_server = False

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
                    f"connection attempt did not complete within {timeout} seconds"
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
                        family, ip, quic_config, webtransport_config, timeout, loop.time() + timeout
                    )
                    return
                except ConnectTimeoutError as exc:
                    last_error = exc
                    await self._abandon_attempt()
                    continue
            if last_error is not None:
                raise last_error
            raise ConnectTimeoutError(
                f"connection attempt did not complete within {timeout} seconds"
            )

        except BaseException:
            # キャンセル (asyncio.wait_for のタイムアウト等) でも開いた
            # transport を残さない。残すと再入ガードに塞がれて再試行できない
            await self._abandon_attempt()
            raise
        finally:
            self._connecting = False

    async def _abandon_attempt(self) -> None:
        """失敗試行の後始末をして次候補に備える

        ソケットを閉じて参照を破棄する (quic 側の同名処理と同形。こちらに
        バックグラウンドタスクは無いため同期処理で足りる)。
        """
        if self._socket is not None:
            self._socket.close()
            self._socket = None
        self._quic_connection = None
        self._webtransport_session = None
        self._local_addr = None
        self._remote_addr = None
        self._session_id = -1
        self._pending_session_ready = None
        self._running = False
        self._connected = False

    async def _connect_one(
        self,
        family: socket.AddressFamily,
        ip: str,
        quic_config: quic.Config,
        webtransport_config: h3_low.Config,
        timeout: float,
        deadline: float,
    ) -> None:
        """単一候補への接続を試みる。失敗時は具体例外を送出する

        Args:
            family: ソケット family
            ip: 接続先の数値 IP (TLS 検証には元のホスト名を使う)
            quic_config: QUIC 設定 (family 非依存のため呼び出し側で生成)
            webtransport_config: WebTransport 設定 (同上)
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
                self._quic_connection = quic.Connection.create_client(
                    quic_config,
                    self._local_addr,
                    (ip, self._port),
                )
            except RuntimeError as exc:
                # アドレス解決失敗など、生成自体の失敗は接続拒否に寄せる
                # (TLS ハンドシェイク前段での接続拒否)
                raise QuicConnectionError(
                    0, f"failed to create QUIC client connection: {exc}"
                ) from exc
            self._webtransport_session = h3_low.Session.create_client(webtransport_config)

            await self._send_pending()
            self._running = True

            handshake_done = False
            while not handshake_done and self._running and loop.time() < deadline:
                await self._receive()

                while True:
                    quic_event = self._quic_connection.next_event()
                    if quic_event is None:
                        break

                    if quic_event.type == quic.EventType.HANDSHAKE_COMPLETED:
                        handshake_done = True
                        break
                    elif quic_event.type == quic.EventType.CONNECTION_CLOSED:
                        self._running = False
                        raise QuicHandshakeError("QUIC handshake failed before completion")

                await self._send_pending()
                # 損失検出タイマーを駆動する (run() と同形)。送受信だけでは
                # 再送が起きず、1 パケットのロスで確立が止まる
                quic_timeout = self._quic_connection.get_timeout()
                if quic_timeout is not None and quic_timeout <= 0:
                    self._quic_connection.handle_timeout()
                await asyncio.sleep(0.01)

            if not handshake_done:
                self._running = False
                raise ConnectTimeoutError(
                    f"QUIC handshake did not complete within {timeout} seconds"
                )

            # サーバーの transport parameter を検証する
            # (draft-ietf-webtrans-http3-17 Section 3.1)。要件未達なら
            # CONNECT を送らずにセッションを確立しない。reset_stream_at の
            # 扱い (実ブラウザ互換のため必須としない) は
            # meets_transport_param_requirements の docstring を参照する
            if self._quic_connection is None or not meets_transport_param_requirements(
                self._quic_connection
            ):
                self._running = False
                raise WebTransportProtocolError(
                    0, "server transport parameters do not meet WebTransport requirements"
                )

            self._setup_streams()
            await self._send_pending()

            # サーバーの SETTINGS を受信するまで待機する。制御ストリーム ID に
            # 依存せず、is_webtransport_ready() が SETTINGS の 3 設定
            # (wt_enabled / enable_connect_protocol / h3_datagram) を直接判定
            # する (draft-16 Section 3.1 / RFC 9114 Section 6.2.1)
            while (
                not self._webtransport_session.is_webtransport_ready()
                and self._running
                and loop.time() < deadline
            ):
                await self._receive()

                while True:
                    quic_event = self._quic_connection.next_event()
                    if quic_event is None:
                        break

                    if quic_event.type == quic.EventType.STREAM_DATA:
                        # サーバーからの制御ストリームデータを処理
                        self._webtransport_session.receive_stream_data(
                            quic_event.stream_id,
                            quic_event.data,
                            quic_event.fin,
                        )
                    elif quic_event.type == quic.EventType.CONNECTION_CLOSED:
                        self._running = False
                        raise connection_error(
                            self._quic_connection,
                            "QUIC connection closed while waiting for SETTINGS",
                        )

                await self._send_pending()
                # 損失検出タイマーを駆動する (run() と同形)。送受信だけでは
                # 再送が起きず、1 パケットのロスで確立が止まる
                quic_timeout = self._quic_connection.get_timeout()
                if quic_timeout is not None and quic_timeout <= 0:
                    self._quic_connection.handle_timeout()
                await asyncio.sleep(0.01)

            if not self._webtransport_session.is_webtransport_ready():
                self._running = False
                raise ConnectTimeoutError(
                    f"HTTP/3 SETTINGS with WebTransport support not received within {timeout} seconds"
                )

            request_stream_id = self._quic_connection.open_stream(True)
            if self._webtransport_session.connect(request_stream_id, self._url, self._origin):
                self._session_id = request_stream_id
                await self._send_pending()

                # 2xx 応答 (または非 2xx 拒否) を待つ (draft-16 Section 3.2 の
                # 「From the client's perspective, a WebTransport session is
                # established when the client receives a 2xx response」)。
                # SESSION_READY (2xx 全般) で復帰し、SESSION_REJECTED (最終応答が
                # 非 2xx。1xx 中間応答では発火しない。RFC 9110 Section 15.2) で
                # WebTransportSessionRejectedError を送出する (h2 側の
                # connect と同型)。SESSION_READY は run() のコールバック経路を
                # 確保するため未配信バッファへ引き継ぐ
                accepted = False
                while not accepted and self._running and loop.time() < deadline:
                    # WebTransport セッションのイベントを確認する (2xx 応答の
                    # 受信で SESSION_READY が発火する)
                    while True:
                        event = self._webtransport_session.next_event()
                        if event is None:
                            break
                        if event.type == h3_low.EventType.SESSION_READY:
                            self._pending_session_ready = event.session_id
                            accepted = True
                            # 同一バッチの後続イベント (2xx + FIN 同時受信時の
                            # SESSION_CLOSED 等) で失敗扱いにしないため、ドレイン
                            # を抜ける (残ったイベントはキューに残り、run() で
                            # 処理される)
                            break
                        if event.type == h3_low.EventType.RESET_STREAM:
                            # 受理前ストリームの拒否などで nghttp3 が QUIC
                            # RESET_STREAM の送出を要求している (run() と同じ変換)
                            self._quic_connection.reset_stream(event.stream_id, event.error_code)
                            continue
                        if event.type == h3_low.EventType.STOP_SENDING:
                            # 受理前ストリームの上限超過などで nghttp3 が QUIC
                            # STOP_SENDING の送出を要求している (run() と同じ変換)
                            self._quic_connection.stop_sending(event.stream_id, event.error_code)
                            continue
                        if event.type == h3_low.EventType.SESSION_REJECTED:
                            self._connected = False
                            self._running = False
                            raise WebTransportSessionRejectedError(event.status_code)
                        if event.type == h3_low.EventType.SESSION_CLOSED:
                            self._connected = False
                            self._running = False
                            raise WebTransportSessionClosedError(
                                event.error_code, event.error_message
                            )
                    if accepted:
                        break
                    if self._quic_connection.is_closed():
                        self._connected = False
                        self._running = False
                        raise connection_error(
                            self._quic_connection,
                            "QUIC connection closed while waiting for 2xx response",
                        )
                    # 受信した QUIC イベントを WebTransport セッションへ流す。
                    # run() の _process_quic_events が処理する変換のうち、
                    # connect() の応答待ちに必要な経路 (STREAM_DATA /
                    # DATAGRAM / STREAM_RESET / CONNECTION_CLOSED) をここで
                    # 行う (connect() 中は run() を実行できないため)
                    await self._receive()
                    while True:
                        quic_event = self._quic_connection.next_event()
                        if quic_event is None:
                            break
                        if quic_event.type == quic.EventType.STREAM_DATA:
                            self._webtransport_session.receive_stream_data(
                                quic_event.stream_id,
                                quic_event.data,
                                quic_event.fin,
                            )
                        elif quic_event.type == quic.EventType.DATAGRAM:
                            self._webtransport_session.receive_datagram(quic_event.data)
                        elif quic_event.type == quic.EventType.STREAM_RESET:
                            self._webtransport_session.close_stream(
                                quic_event.stream_id, quic_event.error_code
                            )
                        elif quic_event.type == quic.EventType.CONNECTION_CLOSED:
                            self._connected = False
                            self._running = False
                            raise connection_error(
                                self._quic_connection,
                                "QUIC connection closed while waiting for 2xx response",
                            )
                    await self._send_pending()
                    # 損失検出タイマーを駆動する (run() と同形)。送受信だけでは
                    # 再送が起きず、1 パケットのロスで確立が止まる
                    quic_timeout = self._quic_connection.get_timeout()
                    if quic_timeout is not None and quic_timeout <= 0:
                        self._quic_connection.handle_timeout()
                    await asyncio.sleep(0.01)
                if not accepted:
                    # 応答なし (応答が 2xx でも非 2xx でもなく deadline 到達) で
                    # 確立できない。以後の run() は呼ばず close() する前提
                    # (セッション ID の後始末は close() に依存する)
                    self._connected = False
                    self._running = False
                    raise ConnectTimeoutError(f"2xx response not received within {timeout} seconds")

                self._connected = True
                return

            self._connected = False
            self._running = False
            raise connection_error(self._quic_connection, "failed to send CONNECT request")

        except TimeoutError as exc:
            # 現状 try 内で wait_for を使うのは _receive のみであり、そこは
            # 吸収済みである。将来の経路追加に備え、漏れた TimeoutError は
            # deadline 到達として明示的に受ける
            self._running = False
            self._connected = False
            if self._socket is not None:
                self._socket.close()
                self._socket = None
            raise ConnectTimeoutError(
                f"connection attempt did not complete within {timeout} seconds"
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

    async def open_stream(self, unidirectional: bool = False) -> int:
        """WebTransport ストリームを開く

        失敗した場合は -1 を返す。失敗条件は、セッション終了後・非 2xx
        拒否後・未確立 (connect 失敗後)・接続クローズ済みである。h3 層の
        登録に失敗した場合は、開いた QUIC ストリームを RESET_STREAM で
        解放してから -1 を返す (RESET_STREAM の送出は run() の送信ループ
        に委ねられる)。

        Args:
            unidirectional: 単方向ストリームにするかどうか

        Returns:
            ストリーム ID。失敗した場合は -1
        """
        if self._quic_connection is None or self._webtransport_session is None:
            return -1

        stream_id = self._quic_connection.open_stream(not unidirectional)
        if stream_id < 0:
            return -1

        # h3 層の登録に失敗した場合は、開いた QUIC ストリームをリセットして
        # -1 を返す (Server.open_stream と対称)。リセットしないとローカルの
        # ストリーム状態が接続終了まで open のまま残る。リセットすることで
        # ストリームを終了状態にし、ピアにもストリーム終了を通知する
        # (RFC 9000 Section 19.11 のストリーム数制限は接続の寿命全体に対す
        # る累積数であり、リセットしても回復しない)。h3 層への通知は不要。
        # ストリームは stream_info_ に未登録のためである
        if not self._webtransport_session.open_stream(self._session_id, stream_id, unidirectional):
            self._quic_connection.reset_stream(stream_id, 0)
            return -1

        return stream_id

    async def send_stream_data(
        self,
        stream_id: int,
        data: bytes,
        fin: bool = False,
    ) -> None:
        """ストリームにデータを送信する

        stream_info_ に未登録のストリーム (セッション ID を復元できない)
        への送信と、受信済みの単方向ストリーム (クライアント起点 %4==2 /
        サーバー起点 %4==3) への送信は黙って無視される。

        Args:
            stream_id: ストリーム ID
            data: 送信データ
            fin: ストリームを終了するか

        Raises:
            ValueError: h3 セッション生成済みで data が 1 MiB 超の場合
        """
        if self._webtransport_session is None:
            return

        self._webtransport_session.send_stream_data(stream_id, data, fin)
        await self._send_pending()

    async def send_datagram(self, data: bytes) -> None:
        """データグラムを送信する

        終了したセッション ID への送信は無視される
        (draft-ietf-webtrans-http3-17 Section 6 の MUST)。

        Args:
            data: 送信データ

        Raises:
            ValueError: h3 セッション生成済みで data が 1 MiB 超の場合
        """
        if self._webtransport_session is None:
            return

        self._webtransport_session.send_datagram(self._session_id, data)
        await self._send_pending()

    async def close_stream(self, stream_id: int, error_code: int = 0) -> None:
        """ストリームを閉じる (RESET_STREAM)

        Args:
            stream_id: ストリーム ID
            error_code: エラーコード
        """
        await self.reset_stream(stream_id, error_code)

    async def reset_stream(self, stream_id: int, error_code: int = 0) -> None:
        """ストリームをリセットする (QUIC RESET_STREAM + nghttp3 通知)

        データストリームのアプリケーションエラーコードは
        WT_APPLICATION_ERROR レンジへリマップしてワイヤに載せる
        (draft-ietf-webtrans-http3-17 Section 4.4)。CONNECT ストリームは
        リマップしない。error_code が 0xffffffff を超える場合は
        ValueError を上げる。

        Args:
            stream_id: ストリーム ID
            error_code: アプリケーションエラーコード (CONNECT 以外) または
                HTTP/3 エラーコード (CONNECT)
        """
        if self._webtransport_session is None:
            return

        # quic 経路と nghttp3 経路の双方に同じワイヤコードを載せる。
        # map_send_error_code / reset_stream が CONNECT 判定とリマップを
        # 行い、quic には変換後、Session.reset_stream にはアプリコードを
        # 渡す (内部で再度リマップする)
        wire_error_code = self._webtransport_session.map_send_error_code(
            stream_id,
            error_code,
        )
        # ピアが reset_stream_at を広告している場合、リセット送出前に送信待ちを
        # 掃いて WT ヘッダーを QUIC 層へ書き出す。ngtcp2 は FLUSH 指定時に
        # リセット時点の書き込み済みオフセットを Reliable Size に設定した
        # RESET_STREAM_AT を送出するため、ヘッダーが未書き込み (ストリームを
        # 開いた直後でデータ未送信) のままリセットすると Reliable Size が 0 に
        # なり、ピアがセッション ID を復元できない
        # (draft-ietf-webtrans-http3-17 Section 4.4 の MUST)。ピアが広告しない
        # 場合は RESET_STREAM_AT を送出できず MUST を満たせないため、従来の
        # 挙動 (ヘッダー未書き込みのまま通常の RESET_STREAM) を保つ
        if (
            self._quic_connection is not None
            and self._quic_connection.remote_reset_stream_at is True
        ):
            await self._send_pending_before_reset(stream_id)
        if self._quic_connection is not None:
            self._quic_connection.reset_stream(stream_id, wire_error_code)
        self._webtransport_session.reset_stream(stream_id, error_code)
        await self._send_pending()

    async def stop_sending(self, stream_id: int, error_code: int = 0) -> None:
        """ピアに送信停止を要求する (QUIC STOP_SENDING)

        データストリームのアプリケーションエラーコードは
        WT_APPLICATION_ERROR レンジへリマップしてワイヤに載せる
        (draft-ietf-webtrans-http3-17 Section 4.4 の MUST)。CONNECT
        ストリームはリマップしない。STOP_SENDING を受けたピアは
        RFC 9000 Section 3.5 の MUST により RESET_STREAM を返す。
        `reset_stream` がストリーム破棄を nghttp3 へ通知するのに対し、
        本メソッドは受信の停止だけを要求し nghttp3 の状態は変えない。

        Args:
            stream_id: ストリーム ID
            error_code: アプリケーションエラーコード (CONNECT 以外) または
                HTTP/3 エラーコード (CONNECT)
        """
        if self._webtransport_session is None:
            return

        wire_error_code = self._webtransport_session.map_send_error_code(
            stream_id,
            error_code,
        )
        if self._quic_connection is not None:
            self._quic_connection.stop_sending(stream_id, wire_error_code)
        await self._send_pending()

    async def _process_quic_events(self) -> bool:
        """QUIC イベントを処理する

        Returns:
            接続が継続する場合は True
        """
        if self._quic_connection is None or self._webtransport_session is None:
            return False

        while True:
            quic_event = self._quic_connection.next_event()
            if quic_event is None:
                break

            if quic_event.type == quic.EventType.STREAM_DATA:
                # CONNECT ストリームのピア側 FIN を記録する。待機開始前の
                # 観測も拾うため、待機中に限らず常時記録する
                if quic_event.fin and self._is_closing_connect_stream(quic_event.stream_id):
                    self._peer_closed_session_ids.add(quic_event.stream_id)
                self._webtransport_session.receive_stream_data(
                    quic_event.stream_id,
                    quic_event.data,
                    quic_event.fin,
                )
            elif quic_event.type == quic.EventType.DATAGRAM:
                self._webtransport_session.receive_datagram(quic_event.data)
            elif quic_event.type == quic.EventType.STREAM_RESET:
                # CONNECT 判定は close_stream が session_ids_ から消す前に行う
                is_connect_stream = (
                    quic_event.stream_id in self._webtransport_session.get_session_ids()
                )
                # 待機中の CONNECT ストリームのピア側リセットも終了とみなす
                if self._is_closing_connect_stream(quic_event.stream_id):
                    self._peer_closed_session_ids.add(quic_event.stream_id)
                # 対向からの RESET_STREAM を nghttp3 に通知する
                self._webtransport_session.close_stream(
                    quic_event.stream_id,
                    quic_event.error_code,
                )
                if self._on_stream_reset is not None:
                    await self._on_stream_reset(
                        quic_event.stream_id,
                        deliver_stream_reset_error_code(
                            wire_error_code=quic_event.error_code,
                            is_connect_stream=is_connect_stream,
                        ),
                    )
            elif quic_event.type == quic.EventType.STOP_SENDING:
                # ピアの送信停止要求を nghttp3 へ転送する (書き込み側の終了)。
                # 転送しないと nghttp3 は書き込み側を生存とみなし、送信データを
                # 返し続ける (RFC 9000 Section 3.5 は Ready / Send 状態での
                # RESET_STREAM 送出を MUST、Data Sent 状態での延期を MAY と
                # 定め、ngtcp2 が自動送出する)。読み取り側を中断する
                # close_stream とは異なり、受信方向は生存したままである。
                # WebTransport のデータストリーム以外 (CONNECT ストリーム・
                # WebTransport 以外のストリーム) はセッション ID を解決できない
                # ため、転送も通知もしない。CONNECT ストリームの書き込み側を
                # 終端すると、セッション終了の経路 (WT_CLOSE_SESSION の送出等)
                # と衝突する
                if self._webtransport_session.stream_wt_session_id(quic_event.stream_id) is None:
                    continue
                self._webtransport_session.shutdown_stream_write(quic_event.stream_id)
                if self._on_stop_sending is not None:
                    await self._on_stop_sending(
                        quic_event.stream_id,
                        deliver_stream_reset_error_code(
                            wire_error_code=quic_event.error_code,
                            is_connect_stream=False,
                        ),
                    )
            elif quic_event.type == quic.EventType.CONNECTION_CLOSED:
                # エラーで終了した場合は run() の終端で例外にする (正常終了
                # では None のまま)
                self._terminal_error = quic_terminal_error(
                    self._quic_connection, quic_event.error_code, quic_event.reason
                )
                return False

        return True

    async def _process_webtransport_events(self) -> None:
        """WebTransport イベントを処理する"""
        if self._webtransport_session is None or self._quic_connection is None:
            return

        while True:
            webtransport_event = self._webtransport_session.next_event()
            if webtransport_event is None:
                break

            if webtransport_event.type == h3_low.EventType.SESSION_READY:
                if self._on_session_ready is not None:
                    await self._on_session_ready(webtransport_event.session_id)

            elif webtransport_event.type == h3_low.EventType.SESSION_CLOSED:
                self._connected = False
                # エラーコード付きの終了は run() の終端で例外にする
                # (0 は正常終了として扱う)
                if webtransport_event.error_code != 0:
                    self._terminal_error = WebTransportSessionClosedError(
                        webtransport_event.error_code,
                        webtransport_event.error_message,
                    )
                if self._on_session_closed is not None:
                    await self._on_session_closed(webtransport_event.session_id)

            elif webtransport_event.type == h3_low.EventType.GOAWAY:
                # graceful shutdown の通知であり、接続もセッションも継続する
                # (draft-ietf-webtrans-http3-17 Section 4.7)。初回受信でのみ
                # 通知し、2 回目以降は GOAWAY ID の異同を問わず通知しない
                if not self._goaway_notified:
                    self._goaway_notified = True
                    if self._on_goaway is not None:
                        await self._on_goaway(webtransport_event.goaway_id)

            elif webtransport_event.type == h3_low.EventType.STREAM_DATA:
                if self._on_stream_data is not None:
                    await self._on_stream_data(
                        webtransport_event.stream_id,
                        webtransport_event.data,
                    )

            elif webtransport_event.type == h3_low.EventType.DATAGRAM:
                if self._on_datagram is not None:
                    # receive_datagram が Quarter Stream ID から session_id を
                    # 復元し、セッション ID を検証する
                    # (draft-ietf-webtrans-http3-17 Section 4.5 / Section 4)。
                    # 範囲外のセッション ID は接続クローズとなり、終了した・
                    # 一度も確立されていないセッション ID 宛のデータグラムは
                    # 破棄されるため、ここに到達するのは生存セッションの
                    # データグラムのみである
                    await self._on_datagram(webtransport_event.data)

            elif webtransport_event.type == h3_low.EventType.RESET_STREAM:
                # nghttp3 が QUIC RESET_STREAM の送出を要求している
                self._quic_connection.reset_stream(
                    webtransport_event.stream_id,
                    webtransport_event.error_code,
                )

            elif webtransport_event.type == h3_low.EventType.STOP_SENDING:
                # nghttp3 が QUIC STOP_SENDING の送出を要求している
                self._quic_connection.stop_sending(
                    webtransport_event.stream_id,
                    webtransport_event.error_code,
                )

            elif webtransport_event.type == h3_low.EventType.ERROR:
                # 次の H3 接続エラーだけ接続クローズを扱う。それ以外の
                # nghttp3 エラーは対象外
                # - 0x0105 (H3_FRAME_UNEXPECTED): 双方向ストリームの最初の
                #   フレーム以外に WT_STREAM が現れた
                # - 0x0108 (H3_ID_ERROR): データグラムの不正なセッション ID
                if webtransport_event.error_code not in (0x0105, 0x0108):
                    continue
                # プロトコルエラーによる接続クローズ。run() の終端で送出する
                # 例外として記録する
                self._terminal_error = WebTransportProtocolError(
                    webtransport_event.error_code,
                    webtransport_event.error_message,
                )
                self._quic_connection.close(
                    webtransport_event.error_code,
                    webtransport_event.error_message,
                )
                await self._send_pending()
                # ローカル側のクローズ後は接続を終了扱いにして run() を終了させ、
                # 同一バッチに積まれた残りのイベント (クローズ後に配送される
                # データグラム等) の処理を打ち切る
                self._running = False
                self._connected = False
                break

    async def _close_on_protocol_error(self) -> None:
        """WebTransport over HTTP/3 プロトコルエラー検知時に QUIC を閉じる

        RFC 9114 Section 5.3 (Immediate Application Closure) に沿って
        QUIC CONNECTION_CLOSE を送出する。error_code は
        Http3ErrorCode.GENERAL_PROTOCOL_ERROR (RFC 9114 Section 8.1)。
        """
        if self._quic_connection is not None and not self._quic_connection.is_closed():
            self._quic_connection.close(
                Http3ErrorCode.GENERAL_PROTOCOL_ERROR, "webtransport over http/3 protocol error"
            )
        await self._send_pending()

    async def run(self) -> None:
        """メインループを実行する

        接続が終了するまでブロックする。接続またはセッションがエラーで
        終了した場合は、その原因を表す例外を送出して終了する (正常終了と
        ローカルからの close() では送出しない)。
        """
        if self._quic_connection is None:
            raise RuntimeError("client is not connected")

        # connect() が消費した SESSION_READY を引き継ぐ (コールバック登録の
        # 順序に依存せず、イベントループで発火させる)
        if self._pending_session_ready is not None:
            pending_session_id = self._pending_session_ready
            self._pending_session_ready = None
            if self._on_session_ready is not None:
                await self._on_session_ready(pending_session_id)

        while self._running:
            received = await self._receive(self._wait)

            connection_alive = await self._process_quic_events()
            if not connection_alive:
                self._running = False
                break

            await self._process_webtransport_events()
            sent = await self._send_pending()

            # WebTransport over HTTP/3 層のプロトコルエラーで低レベルが
            # 自主クローズしたとき、QUIC の CONNECTION_CLOSED イベントは
            # 発火しないため、is_closed() を確認して QUIC 層に
            # CONNECTION_CLOSE を送出しつつ run() を終了する
            if self._webtransport_session is not None and self._webtransport_session.is_closed():
                if self._quic_connection is not None and not self._quic_connection.is_closed():
                    await self._close_on_protocol_error()
                self._running = False
                self._connected = False
                break

            timeout = self._quic_connection.get_timeout()
            if timeout is not None and timeout <= 0:
                self._quic_connection.handle_timeout()
                # タイマー処理で再送や ACK が積まれた可能性があるため
                # もう一度送信待ちを掃く
                sent += await self._send_pending()
            # 受信待ちは次のタイマー期限に合わせる。期限までに受信が
            # 無ければ戻ってタイマーを処理する
            self._wait = self._timeout_seconds()

            # 待機は _receive 側の受信待ちに任せる。ここで重ねて sleep
            # すると、受信のたびに期限ぶんの遅延が積み上がり、RTT の
            # 過大評価 (pacing / PTO の過大化) を招く。受信も送信も無く
            # 即座に戻ってきた場合だけ他のタスクへ 1 回譲る
            if received == 0 and sent == 0:
                await asyncio.sleep(0)

        # 接続またはセッションがエラーで終了した場合は、その原因を送出する
        if self._terminal_error is not None:
            raise self._terminal_error

    def _is_closing_connect_stream(self, stream_id: int) -> bool:
        """ピア側終了の観測対象 CONNECT ストリームかどうか

        待機中のセッションか、確立済みセッションの CONNECT ストリームの
        いずれかに一致する場合に真を返す。待機開始前の観測も拾うため、
        待機中に限らず判定する
        """
        if self._webtransport_session is None:
            return False
        return (
            stream_id == self._close_wait_session_id
            or stream_id in self._webtransport_session.get_session_ids()
        )

    async def _wait_for_peer_close(self, session_id: int) -> bool:
        """CONNECT ストリームのピア側終了を待つ。観測したら True を返す

        draft-ietf-webtrans-http3-17 Section 6 末尾の SHOULD (ピアの
        CONNECT ストリームクローズを待ってから CONNECTION_CLOSE を送り、
        WT_CLOSE_SESSION を best-effort で届ける) に従う。将来改訂される
        可能性がある。終了条件はピア終了の観測・CONNECTION_CLOSE 受信・
        タイムアウトであり、いずれも呼び出し側は閉じる処理へ進む
        """
        if self._quic_connection is None or self._webtransport_session is None:
            return False
        if self._close_wait_timeout <= 0:
            return session_id in self._peer_closed_session_ids
        loop = asyncio.get_running_loop()
        deadline = loop.time() + self._close_wait_timeout
        while loop.time() < deadline:
            await self._receive()
            if not await self._process_quic_events():
                return session_id in self._peer_closed_session_ids
            # WebTransport 層イベントのコールバックは起こさない (close() 前の
            # 従来動作を保ち、run() 並行時のコールバック再入を避ける。
            # FIN / RESET の観測は _process_quic_events 側で行う。
            # なお QUIC の _on_stream_reset は _process_quic_events 経由で
            # 発火し得る)
            await self._send_pending()
            if session_id in self._peer_closed_session_ids:
                return True
            timeout = self._quic_connection.get_timeout()
            if timeout is not None and timeout <= 0:
                self._quic_connection.handle_timeout()
        return session_id in self._peer_closed_session_ids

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

    async def close(self, error_code: int = 0, error_message: str = "") -> None:
        """接続を閉じる

        WT_CLOSE_SESSION 送出後に CONNECT ストリームのピア側終了を
        close_wait_timeout の上限まで待ってから CONNECTION_CLOSE を送る
        (draft-ietf-webtrans-http3-17 Section 6 の SHOULD による
        best-effort 配信)。上限で打ち切った場合も閉じる処理へ進む。
        待機中のユーザーコールバック例外時は後始末を終えてから送出する

        Args:
            error_code: セッション終了の Application Error Code (32 bit)
            error_message: セッション終了の Application Error Message
                (UTF-8)。1024 バイトを超える場合は UTF-8 文字境界で
                切り詰められる (draft-ietf-webtrans-http3-17 Section 6)
        """
        # 未配信の SESSION_READY を破棄する (再 connect() の際に古い
        # セッション ID で発火させないため)
        self._pending_session_ready = None
        # 次回 connect() で GOAWAY を再度通知できるようにする
        self._goaway_notified = False
        self._running = False
        self._connected = False

        try:
            if self._webtransport_session is not None and self._session_id >= 0:
                # WT_CLOSE_SESSION カプセルを先に送出してから QUIC を閉じる
                session_id = self._session_id
                self._webtransport_session.close_session(
                    session_id,
                    error_code,
                    error_message,
                )
                await self._send_pending()
                self._session_id = -1
                self._close_wait_session_id = session_id
                try:
                    if self._close_wait_timeout <= 0:
                        self._close_wait_result = "skipped"
                    elif await self._wait_for_peer_close(session_id):
                        self._close_wait_result = "peer-closed"
                    else:
                        self._close_wait_result = "timeout"
                finally:
                    self._close_wait_session_id = None
        finally:
            # 待機の成否・例外・キャンセルにかかわらず閉じる処理へ進む
            try:
                if self._quic_connection is not None:
                    self._quic_connection.close()
                    await self._send_pending()
            finally:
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
