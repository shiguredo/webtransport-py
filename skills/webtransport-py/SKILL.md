---
name: webtransport-py
description: Python の WebTransport ライブラリ webtransport-py (import 名 webtransport) の利用リファレンス。WebTransport over HTTP/3 / HTTP/2、QUIC、HTTP/3、HTTP/2 の asyncio API と Sans I/O API、Config、イベント処理、0-RTT、Connection Migration、証明書検証、DATAGRAM の使い方に関する質問で使用。
---

# webtransport-py

Sans I/O アーキテクチャを採用した WebTransport の Python ライブラリ。WebTransport over HTTP/3 と WebTransport over HTTP/2 の両方に対応し、QUIC、HTTP/3、HTTP/2 を単体のプロトコルとしても利用できる。

## 概要

- Sans I/O アーキテクチャ
  - プロトコル処理と I/O を分離し、任意のイベントループやフレームワークと統合できる
  - QUIC は ngtcp2、HTTP/3 は nghttp3、HTTP/2 は nghttp2-v2 を採用
- 二層 API 設計
  - Sans I/O API: プロトコル処理のみを提供する低レベル API (C 拡張)
  - asyncio API: すぐに使える高レベルなクライアント / サーバー実装
- Python Free-Threading (3.15t / 3.14t) 対応

## インストールと動作環境

```bash
uv add webtransport-py
```

- 配布名は `webtransport-py`、import 名は `webtransport`
- 実行時依存はゼロ
- Python 3.15 / 3.15t / 3.14 / 3.14t
- Ubuntu 24.04 LTS x86_64 / arm64、macOS 26 arm64

## モジュール構成

このライブラリは層で構成されている。上から順に、WebTransport (アプリケーション) → HTTP/2・HTTP/3 → QUIC → TLS / TCP・UDP である。

| やりたいこと | 使うもの |
|---|---|
| すぐに WebTransport の通信をしたい | `webtransport.Client` / `webtransport.Server` (`http_version` で HTTP/2 と HTTP/3 を選ぶ) |
| HTTP/3 や HTTP/2 を単体で使いたい | `webtransport.http3` / `webtransport.http2` |
| QUIC を単体で使いたい | `webtransport.quic` |
| I/O を持たない層を自分で駆動したい (E2E テストの異常系再現など) | `webtransport.h3` / `webtransport.h2` / `webtransport.http3` / `webtransport.http2` / `webtransport.quic` の `Session` / `Connection` |

`webtransport.h3` は「WebTransport over HTTP/3」、`webtransport.http3` は「HTTP/3 単体」である。名前が似ているが層が違う。`h3` / `h2` は WebTransport のセッション層だけを持ち、I/O を持たないため、`webtransport.quic.Connection` と自分で結線して使う (「Sans I/O API」参照)。asyncio で使う場合は統一 API の `Client` / `Server` に `HTTPVersion` を渡す。

トップレベル `webtransport` パッケージが公開するサブモジュールは次の 5 つ。例外は層ごとの `exceptions` サブモジュール (`webtransport.quic.exceptions` など) にあり、基底の `WebTransportError` と接続の期限切れを表す `ConnectTimeoutError` はトップレベルから import できる。

| モジュール | 提供内容 | Sans I/O の主クラス | asyncio API | トランスポート |
|---|---|---|---|---|
| `webtransport.h3` | WebTransport over HTTP/3 (Sans-IO) | `Session` | 統一 API (`Client` / `Server` + `HTTPVersion.HTTP3`) | UDP + QUIC |
| `webtransport.h2` | WebTransport over HTTP/2 (Sans-IO、RFC 9297 Capsule) | `Session` | 統一 API (`Client` / `Server` + `HTTPVersion.HTTP2`) | TCP + TLS |
| `webtransport.quic` | QUIC 単体 | `Connection` | `Server` / `Client` | UDP |
| `webtransport.http3` | HTTP/3 単体 | `Connection` | `Server` / `Client` | UDP + QUIC |
| `webtransport.http2` | HTTP/2 単体 | `Connection` | `Server` / `Client` / `ResponseWriter` | TCP + TLS |
| `webtransport.qmux` | QMux (draft-ietf-quic-qmux) | `Connection` | `Server` / `Client` | TCP (+ 任意で TLS) |

`quic` / `http3` / `http2` には `get_version()` があり、それぞれ ngtcp2 / nghttp3 / nghttp2-v2 のバージョン文字列を返す。

## 統一クライアント

WebTransport のクライアントは `webtransport.Client` を使う。プロトコルはモジュールではなく `HTTPVersion` で選ぶ (既定は HTTP/3)。

```python
import asyncio

from webtransport import Client, HTTPVersion


async def main() -> None:
    client = Client(
        url="https://localhost:4433/webtransport",
        http_version=HTTPVersion.HTTP3,
    )

    async def on_stream_data(stream_id: int, data: bytes) -> None:
        print(f"データ受信: {data}")

    client.on_stream_data(on_stream_data)

    await client.connect()
    stream_id = await client.open_stream()
    await client.send_stream_data(stream_id, b"Hello via stream!")
    await client.send_datagram(b"Hello via datagram!")
    await client.close()


asyncio.run(main())
```

`Client(url, http_version=HTTPVersion.HTTP3, verify_peer=True, origin="", close_wait_timeout=3.0, idle_timeout_ns=30000000000, ca_file=None, verify_callback=None, quic_config=None, config=None)`。`idle_timeout_ns` / `ca_file` / `verify_callback` / `quic_config` は HTTP/3 のみ、`config` は HTTP/2 のみで、選択したバージョンと矛盾する引数を渡すと `ValueError` になる。`HTTPVersion` の値は ALPN の識別子と同じ `"h2"` / `"h3"` で、文字列からも作れる。

共通 API は `url` / `host` / `port` / `is_connected` / `session_id` / `http_version` のプロパティと、`connect()` / `run()` / `close(error_code=0, error_message="")` / `open_stream()` / `send_stream_data()` / `send_datagram()` / `reset_stream()` / `stop_sending(stream_id, error_code=0)`、コールバック登録の `on_session_ready` / `on_session_closed` / `on_stream_data` / `on_stream_reset` / `on_stop_sending` / `on_datagram` / `on_goaway` である。`close()` の終了コードと理由は WT_CLOSE_SESSION でピアへ伝わる (1024 バイト超の理由は UTF-8 文字境界で切り詰められる)。`stop_sending` はピアへ送信停止 (STOP_SENDING / WT_STOP_SENDING) を要求し、HTTP/3 ではデータストリームのエラーコードを WT_APPLICATION_ERROR レンジへリマップする。`on_stop_sending` のコールバックは `(stream_id, error_code)` を受け取り、エラーコードは HTTP/3 ではレンジ外のとき None になり得る (HTTP/2 は常に int)。HTTP/3 では WebTransport のデータストリームだけが対象である。

プロトコル固有の API は選択した側のハンドルから呼ぶ。選択していない側は None になる。

| ハンドル | 使える API |
|---|---|
| `client.h3` | `close_stream(stream_id, error_code)` / `migrate()` / `initiate_key_update()` (HTTP/3 のクライアント) |
| `client.h2` | `on_error(callback)` (HTTP/2 のクライアント) |

`on_goaway` のコールバック引数は HTTP バージョンで異なる (HTTP/3 は `(goaway_id)`、HTTP/2 は `(last_stream_id, error_code)`)。`on_stream_reset` のエラーコードは HTTP/3 ではレンジ外のとき None になり得る。

## 統一サーバー

サーバーも `webtransport.Server` を使い、`HTTPVersion` で選ぶ。コールバックはセッションハンドル (`Session`) を受け取る形に統一されている。

```python
import asyncio

from webtransport import HTTPVersion, Server, Session


async def main() -> None:
    server = Server(
        host="0.0.0.0",
        port=4433,
        http_version=HTTPVersion.HTTP3,
        certfile="cert.pem",
        keyfile="key.pem",
    )

    async def on_session_request(session_id: int, headers, addr) -> int | None:
        return None  # None または 200-299 で受理、300-599 で拒否

    async def on_datagram(session: Session, data: bytes) -> None:
        # セッションハンドル経由で返す (addr を渡さない)
        await session.send_datagram(data)

    server.on_session_request(on_session_request)
    server.on_datagram(on_datagram)

    async with server:
        await server.run()


asyncio.run(main())
```

`Server(host, port, http_version=HTTPVersion.HTTP3, certfile=None, keyfile=None, allowed_origins=None, idle_timeout_ns=30000000000, quic_config=None, config=None)`。`certfile` / `keyfile` は HTTP/2 では必須、`idle_timeout_ns` と `quic_config` は HTTP/3 のみ、`config` は HTTP/2 のみで、選択したバージョンと矛盾する引数を渡すと `ValueError` になる。プロパティは `host` / `port` / `actual_port` / `is_running` / `http_version` と `h3` / `h2`。

コールバックの引数は次のとおり。

- `on_session_request(session_id, headers, addr)`: `int | None` を返す
- `on_session_ready(session)` / `on_session_closed(session)`
- `on_stream_data(session, stream_id, data)`
- `on_stream_reset(session, stream_id, error_code)`
- `on_datagram(session, data)`
- `on_goaway(...)`: HTTP/3 は `(goaway_id, addr)`、HTTP/2 は `(last_stream_id, error_code, addr)`
- `on_stop_sending(session, stream_id, error_code)`: HTTP/2 と HTTP/3。HTTP/3 では WebTransport のデータストリームのみが対象で、エラーコードはレンジ外のとき None になり得る (HTTP/2 は常に int)
- `on_error(session, error_code, error_message)`: HTTP/2 のみ

`Session` の共通 API は `session_id` / `addr` / `http_version` プロパティと `open_stream(unidirectional=True)` / `send_stream_data(stream_id, data, fin=False)` / `send_datagram(data)` / `reset_stream(stream_id, error_code=0)` / `stop_sending(stream_id, error_code=0)` / `close_session(error_code=0, error_message="")` である。`close_session` は接続を閉じずにこの WebTransport セッションだけを終了コードと理由付きで閉じ、HTTP/2 と HTTP/3 のどちらでも使える。`addr` は取得できない場合 None になる。プロトコル固有の操作は具象クラスにあり、HTTP/3 は `close_stream()` を持つ。`server.h3` / `server.h2` で実装へ降りられる。

サーバーの `run()` は接続ごとのエラーをコールバックで通知し、例外を送出しない。

## QMux (`webtransport.qmux`)

QMux は TLS/TCP のような双方向バイトストリーム上で QUIC v1 相当のストリームと多重化を提供するプロトコル (draft-ietf-quic-qmux-02) で、dwnx で実装している。QUIC のパケット層を持たないため、Sans-IO はレコード (varint の長さ + QUIC フレーム列) をバイト列として入出力する。

```python
from webtransport import qmux

config = qmux.Config()
client = qmux.Connection.create_client(config)
server = qmux.Connection.create_server(config)

# 受け取ったバイト列を渡し、送信すべきレコードを取り出す
client.receive(record_from_peer)
record = client.pending_record
```

- `Config`: `initial_max_streams_bidi` / `initial_max_streams_uni` / `initial_max_data` / `initial_max_stream_data_bidi_local` / `initial_max_stream_data_bidi_remote` / `initial_max_stream_data_uni` / `max_idle_timeout_ns` / `max_record_size`
- `Connection.create_client(config)` / `Connection.create_server(config)`: 接続を作る。トランスポートパラメータは帯域内で交換するため、TLS が無くても 2 つの接続をバイト列で直結すればハンドシェイクできる
- `receive(data) -> int`: 受信したバイト列を処理する。0 以上は成功、負値は dwnx のライブラリエラー。ピアの CONNECTION_CLOSE を受けた後は -224 (DWNX_ERR_DRAINING) を返す
- `pending_record -> bytes | None`: 送信すべき 1 レコード。無い場合は None
- `timeout -> int | None` / `handle_timeout()`: 次のタイマー期限 (ナノ秒) とその処理
- `open_stream(bidirectional) -> int` / `send_stream_data(stream_id, data, fin=False)` / `close(error_code=0, reason="")`: `close` の理由が 1 レコードに収まらない場合は UTF-8 の文字境界で切り詰める
- `reset_stream(stream_id, error_code=0) -> int` / `stop_sending(stream_id, error_code=0) -> int` / `close_stream(stream_id, error_code=0) -> int`: ローカルのストリーム終了。`reset_stream` は書き込み側の即時終了 (RESET_STREAM)、`stop_sending` は読み取り側の即時終了 (STOP_SENDING)、`close_stream` は両方向の即時終了 (RESET_STREAM + STOP_SENDING) である (`webtransport_ext.quic.Connection` と同じ意味。graceful な書き込み側の終了は `send_stream_data(fin=True)`)。単方向ストリームの向き違いは -201 (DWNX_ERR_INVALID_ARGUMENT)、存在しないストリームは 0 を返す。0 以上は成功、負値は dwnx のライブラリエラー
- `next_event() -> Event | None`: `TRANSPORT_PARAMS_RECEIVED` / `STREAM_DATA` / `STREAM_CLOSED` / `STREAM_RESET` / `STOP_SENDING`
- `get_version()`: dwnx のバージョン文字列
- 設定値と終了コードは dwnx の assert に到達する前に検査する。QUIC varint の上限 (2^62-1) を超える値、ストリーム数が 2^60 を超える値 (RFC 9000 Section 4.6 の上限。超えるとピアが MALFORMED_TRANSPORT_PARAM で拒否する)、`max_record_size` が 16382 未満の値、`max_idle_timeout_ns` が UINT64_MAX の値は `ValueError` になる。同梱の libdwnx は NDEBUG なしでビルドされており、これらは Python の例外ではなくプロセスの abort (SIGABRT) になるため、接続を作る前・dwnx を呼ぶ前に弾いている。`max_record_size` は dwnx が送信のレコード長を 16382 に固定するため、それより大きい値は記録長にも確保量にも影響しない

### asyncio API (`Client` / `Server`)

TCP で接続する。`ssl` に `SSLContext` を渡すと TLS 上で動き、その場合は `alpn_protocols` が必須になる (draft Section 8.1 が QMux over TLS でアプリケーションプロトコルを合意する手段として ALPN を MUST としている)。

```python
from webtransport import qmux

server = qmux.Server("127.0.0.1", 4433)


async def on_stream_data(
    session: qmux.Session,
    stream_id: int,
    data: bytes,
    fin: bool,
) -> None:
    # 双方向ストリームのみエコーする
    if stream_id % 4 == 0:
        await session.send_stream_data(stream_id, data, fin=fin)


server.on_stream_data(on_stream_data)
await server.start()
await server.run()
```

```python
client = qmux.Client("127.0.0.1", 4433)


async def on_stream_data(stream_id: int, data: bytes, fin: bool) -> None:
    print(f"受信: {data}")


client.on_stream_data(on_stream_data)
await client.connect()
stream_id = await client.open_stream()
await client.send_stream_data(stream_id, b"hello", fin=True)
await client.run()
await client.close()
```

- `Client(host, port, config=None, ssl=None, alpn_protocols=None)`: `connect(timeout=10.0)` は TCP 接続とトランスポートパラメータの交換まで待つ。`run()` が受信ループで、`close(error_code=0, reason="")` が終了コードと理由付きの CONNECTION_CLOSE を送る (draft-ietf-quic-qmux-02 Section 7.2 が定める終了で、終了コードはアプリケーションエラーコードとして載る)。理由が 1 レコード (16384 バイト) に収まらない場合は UTF-8 の文字境界で切り詰めて送るため、理由の長さによって終了コードが失われることはない (QMux は 1 フレームが 1 レコードに収まることを Section 3.2 が要求する)。ピアが送った終了コードと理由は dwnx が公開していないため観測できない。`peer_address` / `negotiated_alpn_protocol` / `is_connected` を持つ
- TLS 上で使う場合、接続断と同時クローズ時の TLS 終了失敗 (`ssl.SSLError`。`APPLICATION_DATA_AFTER_CLOSE_NOTIFY` や `RECORD_LAYER_FAILURE` など) は接続断として扱う。`connect()` と `run()` は生の `ssl.SSLError` を漏らさず `QmuxConnectionError` を送出し (原因の `ssl.SSLError` は `__cause__` に残る)、`close()` はすでに切れた接続でも例外を出さない。サーバーの接続ハンドラも未処理例外にせず警告ログに記録する
- クライアントのコールバックは `on_connected()` / `on_closed()` / `on_stream_data(stream_id, data, fin)` / `on_stream_reset(stream_id, error_code)` / `on_stop_sending(stream_id, error_code)`
- `Server(host, port, config=None, ssl=None, alpn_protocols=None)`: `start()` で待ち受け、`run()` で受け付け続け、`stop()` で接続ごと閉じる。`actual_port` で実際に待ち受けているポートが分かる
- サーバーのコールバックは `Session` ハンドルを受け取る (`on_session_ready(session)` / `on_session_closed(session)` / `on_stream_data(session, stream_id, data, fin)` / `on_stream_reset(session, stream_id, error_code)` / `on_stop_sending(session, stream_id, error_code)`)
- `Session` は `session_id` / `peer_address` / `is_closed` と `open_stream(unidirectional=False)` / `send_stream_data(stream_id, data, fin=False)` / `reset_stream(stream_id, error_code=0)` / `stop_sending(stream_id, error_code=0)` / `close_stream(stream_id, error_code=0)` / `close(error_code=0, reason="")` を持つ。QMux の接続がそのまま多重化の単位で、プロトコルにアプリケーション層のセッション識別子は無いため、`session_id` はサーバーが接続ごとに振る連番である
- 例外は `webtransport.qmux.exceptions` にある (`QmuxError` 基底 / `QmuxConnectionError` トランスポートの失敗 / `QmuxProtocolError` プロトコル違反と dwnx のライブラリエラー / `QmuxLibraryErrorCode`)
- ストリームの終了は `Client` と `Session` の `reset_stream(stream_id, error_code=0)` (書き込み側の即時終了。RESET_STREAM) / `stop_sending(stream_id, error_code=0)` (読み取り側の即時終了。STOP_SENDING) / `close_stream(stream_id, error_code=0)` (両方向の即時終了。RESET_STREAM + STOP_SENDING) で行う。`close_stream` は h3 層の同名 API (HTTP/3 のエラーコード空間でストリームを終了する) とは意味もエラーコードの空間も異なり、QMux の graceful な書き込み側の終了は `send_stream_data(fin=True)` である。単方向ストリームの向き違いは `QmuxProtocolError` になり、存在しないストリーム ID は黙って無視される
- DATAGRAM (Unreliable Datagram Extension) は dwnx が未実装のため未対応である

## 例外

例外は層ごとの `exceptions` サブモジュールにある。基底は `webtransport.exceptions.WebTransportError` で、接続の期限切れを表す `webtransport.exceptions.ConnectTimeoutError` と、名前解決の失敗のような接続前の失敗を表す `webtransport.exceptions.ConnectFailedError` はトップレベルから import できる。

| モジュール | 基底 | 例外 |
|---|---|---|
| `webtransport.quic.exceptions` | `quic.exceptions.QuicError` | `QuicConnectionError` (`QuicTransportError` / `QuicApplicationError`)、`QuicHandshakeError` |
| `webtransport.http2.exceptions` | `http2.exceptions.Http2Error` | `Http2ConnectionError`、`Http2HandshakeError` |
| `webtransport.http3.exceptions` | `http3.exceptions.Http3Error` | `Http3ConnectionError` |
| `webtransport.h2.exceptions` | `h2.exceptions.WebTransportH2Error` | `WebTransportSessionRejectedError`、`WebTransportSessionClosedError`、`WebTransportProtocolError` |
| `webtransport.h3.exceptions` | `h3.exceptions.WebTransportH3Error` | `WebTransportSessionRejectedError`、`WebTransportSessionClosedError`、`WebTransportProtocolError` |

エラーコードは同じモジュールの `IntEnum` で比較できる。

- `quic.exceptions.QuicTransportErrorCode` (RFC 9000 Section 20.1)
- `quic.exceptions.QuicCryptoErrorCode` (RFC 9001 Section 4.8 の CRYPTO_ERROR 範囲。TLS アラートの値に 0x0100 を加えたもの)
- `http2.exceptions.Http2ErrorCode` (RFC 9113 Section 7)
- `http3.exceptions.Http3ErrorCode` (RFC 9114 Section 8.1 / RFC 9204 Section 8.3 / draft-ietf-webtrans-http3-17 Section 9.5)
- `h2.exceptions.WebTransportErrorCode` (draft-ietf-webtrans-http2-16 Section 3.4。draft では 0xTBD のため 0x50 / 0x51 / 0x52 を使う)
- `h3.exceptions.WebTransportErrorCode` (draft-ietf-webtrans-http3-17 Section 9.5)

例外が持つ属性。

- `error_code`: ワイヤ上のエラーコード (`int`)
- `reason` / `error_message`: ピアが付けた理由、またはライブラリが付けた説明
- `error_code_type` (`quic.exceptions.QuicConnectionError`): `"transport"` / `"application"` / `"local"` (ローカルで検知した終了)
- `frame_type` (`quic.exceptions.QuicConnectionError`): エラーを引き起こしたフレーム種別。不明な場合は -1
- `status_code` / `headers`: `WebTransportSessionRejectedError` が持つ拒否応答の情報

送出する経路。

- WebTransport の `Client.connect()` (`HTTPVersion.HTTP3` / `HTTPVersion.HTTP2`) と `http3.Client.connect()` は、失敗の原因となった層の例外を送出する (期限切れは `ConnectTimeoutError`、非 2xx の拒否は `h3.exceptions.WebTransportSessionRejectedError` など)
- `quic.Client.run()` / `http3.Client.run()` / WebTransport の `Client.run()` は、接続またはセッションがエラーで終了したときにその原因の例外を送出して終了する。正常終了 (NO_ERROR のクローズ・アイドルタイムアウト・`close()`) では送出しない
- 低レベルの Sans I/O API はイベントと戻り値で通知し、例外を送出しない
- ストリーム単位のエラー (`EventType.STREAM_RESET` / `STOP_SENDING` / `RESET_STREAM`)、GOAWAY、`h2.Session` の `on_error` はコールバックとイベントで通知する。接続を終わらせず同じ接続で回復できるため、例外にはしない
- サーバーの `run()` は接続ごとのエラーをコールバックで通知し、例外を送出しない

## asyncio API

いずれのモジュールも次の共通パターンを持つ。

- サーバー: コンストラクタ → `on_*()` でコールバック登録 → `async with server:` → `await server.run()`
- クライアント: コンストラクタ → `on_*()` でコールバック登録 → `await client.connect()` → 送信 → `await client.run()` → `await client.close()`
  - WebTransport の `Client` の `connect()` は `-> None` で、失敗時は原因となった層の具体例外 (`webtransport.quic.exceptions` / `webtransport.http2.exceptions` / `webtransport.h2.exceptions` / `webtransport.h3.exceptions`) と、接続の期限切れを表す `ConnectTimeoutError` を送出する
  - `quic.Client` / `http2.Client` の `connect()` は `-> bool` で接続失敗を例外にしない (誤用である再入は `RuntimeError` になる)。`http2.Client` は成功時に `True` を返す (TCP + TLS の確立のみを見る)
  - `close()` を挟まずに `connect()` を再度呼ぶと `RuntimeError` になる (接続済み・接続中に加え、前回の接続に使った transport が残っている間も拒否する)。`close()` の後は `quic.Client` 以外の 4 層で再度 `connect()` できる (`quic.Client` は 1 インスタンス 1 回の契約で、再接続には新しい `Client` が必要)
- コールバックはすべて async 関数を渡す
- `run()` は受信ループなので、クライアントでは `asyncio.wait_for(client.run(), timeout=...)` や `asyncio.create_task()` と組み合わせる。例外は `quic.Client` で、`connect()` がバックグラウンド受信タスクを起動するため `run()` は接続終了を待つだけの完了待ちになる (起動しなくても受信イベントは処理される。`asyncio.create_task(client.run())` で接続終了まで待てる)

### WebTransport over HTTP/3 (統一 API + `webtransport.h3` の Sans-IO)

draft-16 と draft-17 の SETTINGS_WT_ENABLED を併送し、どちらの codepoint を使うピアとも接続できる。受信側は draft-17 の codepoint を nghttp3 が認識する draft-16 の codepoint に読み替える。双方向ストリームの最初のフレーム以外に WT_STREAM を受信した場合は、H3_FRAME_UNEXPECTED (0x0105) で接続を閉じる。

サーバー:

```python
import asyncio

from webtransport import h3


async def main() -> None:
    server = Server(
        host="0.0.0.0",
        port=4433,
        certfile="cert.pem",
        keyfile="key.pem",
        allowed_origins=["https://example.com"],
    )
    # コールバックのシグネチャ (すべて async)
    # on_session_request(session_id: int, headers: list[tuple[str, str]], addr: tuple[str, int]) -> int | None
    #   None または 200-299 で accept、300-599 で reject (指定 status で応答)。
    #   bool / 非 int / 範囲外は ValueError になり run() が停止する
    # on_session_ready(session_id: int, addr: tuple[str, int])
    # on_session_closed(session_id: int, addr: tuple[str, int])
    # on_stream_data(session_id: int, stream_id: int, data: bytes, addr: tuple[str, int])
    # on_stream_reset(session_id: int, stream_id: int, error_code: int | None, addr: tuple[str, int])
    #   on_stream_reset の session_id は WT ヘッダー未受信のままリセットされた
    #   ストリーム等では -1 になることがある。error_code はデータストリームでは
    #   WT_APPLICATION_ERROR レンジのワイヤコードをアプリコードへ逆変換した値、
    #   レンジ外または予約済みコードポイントでは None (draft-ietf-webtrans-http3-17
    #   Section 4.4 の「no application error code」)
    # on_stop_sending(session_id: int, stream_id: int, error_code: int | None, addr: tuple[str, int])
    #   ピアの送信停止要求 (STOP_SENDING) の通知。WebTransport データストリームのみが
    #   対象で、セッション ID を解決できないストリーム (CONNECT ストリームと
    #   WebTransport 以外のストリーム) では発火しない。受信すると nghttp3 へ書き込み側の
    #   終了を伝え、以後そのストリームへの送信は行われない (受信方向は生存したまま)。
    #   error_code の変換規則は on_stream_reset と同じ (draft-ietf-webtrans-http3-17
    #   Section 4.4)
    # on_datagram(session_id: int, data: bytes, addr: tuple[str, int])
    #   on_datagram の session_id は Quarter Stream ID から復元する
    #   (draft-ietf-webtrans-http3-17 Section 4.5)。仕様逸脱ピアが巨大な
    #   Quarter Stream ID を送った場合は負の値になり得る
    # on_goaway(goaway_id: int, addr: tuple[str, int])
    #   GOAWAY 受信の通知 (draft-ietf-webtrans-http3-17 Section 4.7)。graceful
    #   shutdown の通知であり接続もセッションも継続する。初回受信でのみ発火する。
    #   GOAWAY ID はクライアント→サーバー方向では push ID を表す
    #   (RFC 9114 Section 7.2.6)

    async def on_session_ready(session_id: int, addr: tuple[str, int]) -> None:
        # サーバーから単方向ストリームを開いて送信する (デフォルト単方向)
        # 失敗時は -1 が返るため、送信前にガードする
        stream_id = await server.open_stream(addr, session_id)
        if stream_id >= 0:
            await server.send_stream_data(addr, stream_id, b"Hello from server!")

    async def on_stream_data(
        session_id: int, stream_id: int, data: bytes, addr: tuple[str, int]
    ) -> None:
        # エコーバック
        await server.send_stream_data(addr, stream_id, data)

    async def on_datagram(session_id: int, data: bytes, addr: tuple[str, int]) -> None:
        await server.send_datagram(addr, session_id, data)

    server.on_session_ready(on_session_ready)
    server.on_stream_data(on_stream_data)
    server.on_datagram(on_datagram)

    async with server:
        print(f"サーバー開始: {server.host}:{server.actual_port}")
        await server.run()


asyncio.run(main())
```

`Server.__init__(host, port, certfile=None, keyfile=None, idle_timeout_ns=30_000_000_000, allowed_origins=None, quic_config=None)`。`allowed_origins` は None / 空リストで全オリジンを受理する。`quic_config` は QUIC 層の設定で、省略時は既定値。`alpn_protocols` / `idle_timeout_ns` は常に、`cert_file` / `key_file` は `certfile` / `keyfile` を指定した場合に上書きされる。セッションはサーバーが自動で accept する。プロパティは `host` / `port` / `actual_port` / `is_running`。主なメソッド:

```python
async def send_stream_data(addr: tuple[str, int], stream_id: int, data: bytes, fin: bool = False) -> None
async def send_datagram(addr: tuple[str, int], session_id: int, data: bytes) -> None
async def reset_stream(addr: tuple[str, int], stream_id: int, error_code: int = 0) -> None
async def close_stream(addr: tuple[str, int], stream_id: int, error_code: int = 0) -> None
async def stop_sending(addr: tuple[str, int], stream_id: int, error_code: int = 0) -> None
async def close_session(addr: tuple[str, int], session_id: int, error_code: int = 0, error_message: str = "") -> None
async def open_stream(addr: tuple[str, int], session_id: int, unidirectional: bool = True) -> int
def initiate_key_update(addr: tuple[str, int]) -> bool  # 対象クライアントの TLS 鍵更新を開始
async def start() -> None
async def run() -> None
async def stop() -> None
```

`close_stream` は `reset_stream` に委譲する同一実装 (RESET_STREAM 送出)。ピアが `reset_stream_at` を広告している場合は、リセット前に WT ヘッダーを QUIC 層へ書き出し、`RESET_STREAM_AT` の Reliable Size を WT ヘッダー長以上にしてからリセットする (draft-ietf-webtrans-http3-17 Section 4.4 の MUST)。ピアが広告しない場合は通常の `RESET_STREAM` を送出する。`stop_sending` は QUIC STOP_SENDING を送出し、データストリームのエラーコードは WT_APPLICATION_ERROR レンジへリマップする (draft-ietf-webtrans-http3-17 Section 4.4 の MUST。`reset_stream` と違い nghttp3 の状態は変えない)。ピアからの STOP_SENDING は書き込み側の終了として nghttp3 へ転送され、`on_stop_sending` で通知される (受信方向は生存したまま。RESET_STREAM の送出は ngtcp2 が行う。RFC 9000 Section 3.5)。`close_session` は 1 セッションだけを終了コードと理由付きで閉じ (WT_CLOSE_SESSION)、接続と同一接続上の他セッションは継続する。セッション終了はピアからの WT_CLOSE_SESSION 受信と同じ経路で `on_session_closed` にも通知される。`open_stream` はデフォルト単方向で、双方向指定 (`unidirectional=False`) は `NotImplementedError`、失敗時は -1 を返す。`session_id` には `on_session_ready` で受け取った有効な値を渡す (サーバー起動の双方向ストリームは draft-ietf-webtrans-http3-17 Section 4.3 の "can" に基づく任意実装のため未実装。双方向ストリーム自体はクライアントから開ける)。起動は `async with server:` でも `start()` / `stop()` の明示呼び出しでも行え、`run()` がメインループである。

送信系メソッドの `addr` は接続ごとのキーであり、コールバックで受け取った `addr` をそのまま渡す。キーに無い `addr` を渡した場合、エラーにならず処理が黙って捨てられる。`send_stream_data` / `send_datagram` は addr が登録済みで data が 1 MiB 超なら `ValueError` を送出する (addr の引き当てとセッション確認の後に走る C++ 側のローカル検査)。

クライアント:

```python
import asyncio

from webtransport import WebTransportError, h3


async def main() -> None:
    client = Client(
        url="https://localhost:4433/webtransport",
        verify_peer=False,
        origin="https://example.com",
    )
    # コールバックのシグネチャ (すべて async、サーバーと違い addr は付かない)
    # on_session_ready(session_id: int) / on_session_closed(session_id: int)
    # on_stream_data(stream_id: int, data: bytes)
    # on_stream_reset(stream_id: int, error_code: int | None)
    #   error_code はレンジ外または予約済みコードポイントでは None
    #   (draft-ietf-webtrans-http3-17 Section 4.4)
    # on_stop_sending(stream_id: int, error_code: int | None)
    #   サーバー側と同じ規則 (WebTransport データストリームのみが対象。セッション ID を
    #   解決できないストリームでは発火しない。error_code はレンジ外または予約済み
    #   コードポイントでは None)
    # on_datagram(data: bytes)
    # on_goaway(goaway_id: int)
    #   GOAWAY 受信の通知。graceful shutdown の通知であり接続もセッションも
    #   継続する。初回受信でのみ発火する。GOAWAY ID はサーバー→クライアント
    #   方向ではクライアントが開始した要求の識別子を表す (RFC 9114 Section 7.2.6)

    async def on_stream_data(stream_id: int, data: bytes) -> None:
        print(f"データ受信: {data}")

    client.on_stream_data(on_stream_data)

    try:
        await client.connect()
    except WebTransportError:
        print("接続失敗")
        await client.close()
        return

    stream_id = await client.open_stream()
    await client.send_stream_data(stream_id, b"Hello via stream!")
    await client.send_datagram(b"Hello via datagram!")

    try:
        await asyncio.wait_for(client.run(), timeout=5.0)
    except TimeoutError:
        pass

    await client.close()


asyncio.run(main())
```

`Client.__init__(url, verify_peer=True, origin="", idle_timeout_ns=30_000_000_000, ca_file=None, verify_callback=None, quic_config=None, close_wait_timeout=3.0)`。`url` は `https://host:port/path` 形式 (ポート省略時 443)。`origin` は Origin ヘッダー値で、空文字なら付与しない。`quic_config` は QUIC 層の設定で、省略時は既定値。`alpn_protocols` / `idle_timeout_ns` / `verify_peer` / `server_name` はコンストラクタ引数の値で上書きされる。`close_wait_timeout` は `close()` で CONNECT ストリームのピア側終了を待つ上限 (秒、0 以下なら待たない)。プロパティは `url` / `host` / `port` / `is_connected` / `session_id`。主なメソッド:

```python
async def connect(timeout: float = 10.0) -> None
async def open_stream(unidirectional: bool = False) -> int
async def send_stream_data(stream_id: int, data: bytes, fin: bool = False) -> None
async def send_datagram(data: bytes) -> None
async def reset_stream(stream_id: int, error_code: int = 0) -> None
async def close_stream(stream_id: int, error_code: int = 0) -> None
async def stop_sending(stream_id: int, error_code: int = 0) -> None
async def migrate() -> bool  # Connection Migration (ローカル UDP ソケットを差し替える)
async def run() -> None
async def close(error_code: int = 0, error_message: str = "") -> None
```

`migrate()` は接続と上位層の状態を維持したまま送受信のソケットとアドレスを差し替える (`quic.Client.migrate` と同じ手順)。サーバー側は DCID で接続を照合してアドレスキーを張り替える (RFC 9000 Section 9)。

`close_stream` は `reset_stream` と同じ挙動 (RESET_STREAM 送出)。ピアが `reset_stream_at` を広告している場合は、リセット前に WT ヘッダーを QUIC 層へ書き出し、`RESET_STREAM_AT` の Reliable Size を WT ヘッダー長以上にしてからリセットする (draft-ietf-webtrans-http3-17 Section 4.4 の MUST)。ピアが広告しない場合は通常の `RESET_STREAM` を送出する。`open_stream` はデフォルト双方向で、失敗時は -1 を返す。失敗条件はセッション終了後・非 2xx 拒否後・未確立・接続クローズ済みに加え、Sans I/O の `h3.Session.open_stream` の登録失敗も含む (登録失敗時は開いた QUIC ストリームを RESET_STREAM で解放してから -1 を返す。サーバー側の `open_stream` と同じ)。`connect()` は deadline ベースで bounded に動作し、`close()` を挟まずに再度呼ぶと `RuntimeError` になる (`close()` の後は再度接続できる)。対向 SETTINGS の WebTransport 対応 3 設定 (WT_ENABLED / ENABLE_CONNECT_PROTOCOL / H3_DATAGRAM) を待ってから Extended CONNECT を送り、失敗時は原因となった層の具体例外 (`ConnectTimeoutError` / `ConnectFailedError` / `QuicConnectionError` / `QuicHandshakeError` / `WebTransportProtocolError` / `WebTransportSessionRejectedError` / `WebTransportSessionClosedError`) を送出する。`run()` が受信ループであり、接続またはセッションがエラーで終了した場合は `run()` がその原因の例外を送出して終了する (正常終了では送出しない)。`close()` でセッションと接続を閉じる (`close(error_code, error_message)` は指定した終了コードと理由を持つ WT_CLOSE_SESSION を送出し、ピアの CONNECT ストリームクローズを `close_wait_timeout` の上限まで待ってから接続を閉じる。1024 バイト超の理由は UTF-8 文字境界で切り詰められる。draft-ietf-webtrans-http3-17 Section 6)。`stop_sending(stream_id, error_code)` は QUIC STOP_SENDING を送出し、データストリームのエラーコードは WT_APPLICATION_ERROR レンジへリマップする (同 Section 4.4 の MUST)。ピアからの STOP_SENDING は書き込み側の終了として nghttp3 へ転送され、`on_stop_sending` で通知される (受信方向は生存したまま。RESET_STREAM の送出は ngtcp2 が行う。RFC 9000 Section 3.5)。`send_stream_data` / `send_datagram` は data が 1 MiB 超なら `ValueError` を送出する (h3 セッション未生成の `Client` は送信しないため例外にならない)。

### WebTransport over HTTP/2 (統一 API + `webtransport.h2` の Sans-IO)

`Client` / `Server` は TLS 1.3 以上を必須とする (draft-ietf-webtrans-http2-16 Section 7 準拠。仕様上許容される TLS 1.2 + extended master secret (EMS) の接続も、Python の `ssl` が EMS 交渉の有無を公開しないため現時点では拒否する)。

`Server.__init__(host, port, certfile, keyfile, config=None, allowed_origins=None)` (証明書は必須)。`config` は h2.Config で、省略時は既定値。`allowed_origins` は Server と対称で、None と空リストはどちらも全オリジンを受理する (draft-16 Section 3.2 の Origin 検証 MUST。Origin ヘッダー無しは受理する)。サーバーのコールバックは末尾に `SessionWriter` を受け取る点が h3 と異なる。

```python
# on_session_request(session_id: int, headers: list[tuple[str, str]], addr: tuple[object, ...]) -> int | None
#   None または 200-299 で accept、300-599 で reject (指定 status で応答)。
#   bool / 非 int / 範囲外は ValueError になり接続が閉じる
# on_session_ready(session_writer: SessionWriter)
# on_session_closed(session_writer: SessionWriter)
# on_stream_data(stream_id: int, data: bytes, session_writer: SessionWriter)
# on_stream_reset(stream_id: int, error_code: int, session_writer: SessionWriter)
# on_stop_sending(stream_id: int, error_code: int, session_writer: SessionWriter)
# on_datagram(data: bytes, session_writer: SessionWriter)
# on_error(error_code: int, error_message: str, session_writer: SessionWriter)
#   WT_FLOW_CONTROL_ERROR のみを渡す (WtErrorCode の .value と比較する)
# on_goaway(last_stream_id: int, error_code: int, addr: tuple[object, ...])
#   接続ごとに初回受信のみ発火する
```

`on_session_request` の `addr` は `writer.get_extra_info('peername')` の戻り値で、IPv6 では 4-tuple、IPv4 では 2-tuple になる。peername が取得できない場合は空 tuple で呼ばれる。

`SessionWriter` はセッション単位の送信ハンドルで、`session_id` プロパティと次のメソッドを持つ。

```python
async def open_stream(unidirectional: bool = False) -> int
async def send_stream_data(stream_id: int, data: bytes, fin: bool = False) -> None
async def send_datagram(data: bytes) -> None
async def reset_stream(stream_id: int, error_code: int = 0) -> None
async def stop_sending(stream_id: int, error_code: int = 0) -> None
async def close_session(error_code: int = 0, error_message: str = "") -> None
```

`send_stream_data` / `send_datagram` は `SessionWriter` と `Client` のどちらも data が 1 MiB 超なら `ValueError` を送出する (未接続の `Client` は送信しないため例外にならない)。

`Client.__init__(url, verify_peer=True, origin="", config=None, close_wait_timeout=3.0)`。`connect()` は `close()` を挟まずに再度呼ぶと `RuntimeError` になる (接続済み・接続中に加え、前回の接続に使った transport が残っている間も拒否する。`close()` が完了した後は再度接続できる)。メソッドの形は `Client` と同じだが、`close_stream` は無く、リセットは `reset_stream`、送信停止は `stop_sending` を使う。コールバックは `on_session_ready(session_id: int)` / `on_session_closed(session_id: int)` / `on_stream_data(stream_id: int, data: bytes)` / `on_stream_reset(stream_id: int, error_code: int)` / `on_datagram(data: bytes)` / `on_stop_sending(stream_id: int, error_code: int)` / `on_error(error_code: int, error_message: str)` / `on_goaway(last_stream_id: int, error_code: int)` で、`Client` に無い `on_stop_sending` / `on_error` を持つ (`on_goaway` は h3 にもあり、h2 は `(last_stream_id, error_code)`、h3 は `(goaway_id)` でシグネチャが異なる。addr は付かない)。`connect(timeout: float = 10.0) -> None` は対向の SETTINGS を待ってから Extended CONNECT を送る。失敗時は原因となった層の具体例外 (`ConnectTimeoutError` / `Http2ConnectionError` / `Http2HandshakeError` / `WebTransportSessionRejectedError` / `WebTransportSessionClosedError`) を送出する。Config の上限値超えでは `ValueError` を送出する。`close()` は WT_CLOSE_SESSION 送出後にピアの CONNECT ストリームクローズを `close_wait_timeout` の上限まで待ってから接続を閉じる (0 以下なら待機しない)。`close()` 後は `session_id` が -1 になる。

### QUIC (`webtransport.quic`)

`quic.Server.__init__(host, port, certfile=None, keyfile=None, alpn_protocols=None, idle_timeout_ns=30_000_000_000)`。`alpn_protocols` の既定は `["h3"]`。

`quic.Server` / `quic.Client` の `send_stream_data` / `send_datagram` は data が 1 MiB 超なら `ValueError` を送出する (接続・addr が未確立のときは送信しないため例外にならない)。

```python
# サーバーコールバック
# on_handshake_completed(addr: tuple[str, int])
# on_stream_data(stream_id: int, data: bytes, fin: bool, addr: tuple[str, int])
# on_datagram(data: bytes, addr: tuple[str, int])
# on_stop_sending(stream_id: int, error_code: int, addr: tuple[str, int])
# on_stream_reset(stream_id: int, error_code: int, addr: tuple[str, int])
#   ピアが送信側を中断した RESET_STREAM (RFC 9000 Section 19.4) の通知。
#   待たずに通知する (待機は Client.wait_for_stream_reset)
# on_connection_closed(addr: tuple[str, int])

async def open_stream(addr: tuple[str, int], bidirectional: bool = True) -> int
async def send_stream_data(addr: tuple[str, int], stream_id: int, data: bytes, fin: bool = False) -> None
async def send_datagram(addr: tuple[str, int], data: bytes) -> None
async def shutdown_stream(addr: tuple[str, int], stream_id: int, error_code: int = 0) -> None
async def reset_stream(addr: tuple[str, int], stream_id: int, error_code: int = 0) -> None
async def stop_sending(addr: tuple[str, int], stream_id: int, error_code: int = 0) -> None
async def close(addr: tuple[str, int], error_code: int = 0, reason: str = "") -> None
def initiate_key_update(addr: tuple[str, int]) -> bool  # 対象クライアントの TLS 鍵更新を開始
```

`shutdown_stream` は双方向ストリームでは RESET_STREAM と STOP_SENDING の両方を、単方向ストリームでは ngtcp2 が決める側だけを shutdown する (`quic.Client.shutdown_stream` と同じ意味)。`reset_stream` / `stop_sending` は片方だけを送る QUIC フレーム層の操作である。`close` は指定したクライアントへ終了コードと理由付きの CONNECTION_CLOSE を送出し、接続は `stop()` を呼ばずに 1 つだけ閉じられる (ローカル起点の終了として `on_connection_closed` は発火しない。他クライアントは継続する)。アプリコールバックの中から呼んでも実行中のコールバックは `CancelledError` で中断されず、回収はコールバックが戻った後に行われる (プロトコル違反を検知したアプリがコールバック内から閉じる用途を想定する)。終了コードと理由がピアへ伝わるのはハンドシェイク完了後である (RFC 9000 Section 10.2.3)。

`quic.Client`:

```python
def __init__(
    self,
    host: str,
    port: int,
    alpn_protocols: list[str] | None = None,  # 既定 ["h3"]
    idle_timeout_ns: int = 30_000_000_000,
    verify_peer: bool = True,
    ca_file: str | None = None,
    verify_callback: Callable[[list[bytes]], bool] | None = None,
    session_ticket: bytes | None = None,
    early_transport_params: bytes | None = None,
    enable_early_data: bool = True,
    max_datagram_frame_size: int | None = None,  # None なら既定 65536、0 なら広告しない
) -> None
```

```python
# クライアントコールバック (addr なし)
# on_handshake_completed() / on_connection_closed()
# on_stream_data(stream_id: int, data: bytes, fin: bool)
# on_datagram(data: bytes)
# on_stop_sending(stream_id: int, error_code: int)
# on_session_ticket(ticket: bytes)
# on_early_data_rejected()  (0-RTT early data が受け入れられなかったときに発火)

async def connect(timeout: float = 10.0) -> bool  # バックグラウンド受信タスクを起動し、ハンドシェイク完了を待つ (期限で False)
async def open_stream(bidirectional: bool = True) -> int
async def send_stream_data(stream_id: int, data: bytes, fin: bool = False) -> None
async def recv_stream_data(stream_id: int, timeout: float = 10.0, *, overall_timeout: float | None = None) -> tuple[bytes, bool]  # FIN まで受信し (データ, fin) を返す
async def shutdown_stream(stream_id: int, error_code: int = 0) -> None  # RESET_STREAM と STOP_SENDING を送出して中断
async def wait_for_stream_reset(stream_id: int, timeout: float = 10.0) -> int  # ピアの RESET_STREAM を待ちエラーコードを返す
def discard_recv_state(stream_id: int) -> None  # ストリーム受信状態を明示的に破棄する
async def send_datagram(data: bytes) -> None
async def migrate() -> bool  # Connection Migration
def initiate_key_update() -> bool  # TLS 鍵更新 (RFC 9001 Section 6) を開始
async def run() -> None  # バックグラウンド受信タスクの完了 (接続終了) まで待つ
async def close(error_code: int = 0, reason: str = "") -> int  # 接続を閉じ、close() 中に送出できたパケット数を返す (未接続時は 0)
def register_early_data(data: bytes, fin: bool = False) -> None  # 0-RTT として送信するデータを登録 (connect() の前のみ。1 MiB 超は ValueError。登録ごとに双方向ストリームを 1 本開く)
def export_session_ticket() -> bytes
def export_0rtt_transport_params() -> bytes
def is_early_data_accepted() -> bool
def was_early_data_attempted() -> bool
```

0-RTT / Session Resumption は「初回接続で `on_session_ticket` (または `export_session_ticket()` / `export_0rtt_transport_params()`) を保存 → 再接続時に `session_ticket` と `early_transport_params` をコンストラクタへ渡す」という流れで使う。0-RTT で送るデータは `register_early_data()` で `connect()` の前に登録する (登録ごとに双方向ストリームを 1 本開いて送出する。0-RTT を試行しない接続ではストリームを開けないため送出されずに破棄され、警告ログが出る)。early data がピアに拒否された場合は `on_early_data_rejected()` が発火し、拒否されたデータと紐づくストリームの状態は破棄される (再送は呼び出し側でストリームを開き直す)。証明書のカスタム検証は `verify_callback` に DER 形式の証明書チェーン (`list[bytes]`) を受け取って `bool` を返す関数を渡す。

`connect()` はバックグラウンド受信タスクを起動し、ハンドシェイク完了を `timeout` (既定 10.0 秒) で打ち切る。期限までに確立できない場合は接続を維持したまま `False` を返す (ハンドシェイクが後で完了する可能性がある。後始末は `close()` が担う)。`timeout <= 0` では接続を開始せず即座に `False` を返す。タイムアウト後は `_recv_task` が存続するため、同じ `Client` で `connect()` を再呼び出しすると `RuntimeError` になる (再試行には新規 `Client` が必要。受信タスクを起動する前の失敗では再度 `connect()` できる)。`run()` はバックグラウンド受信タスクの完了 (接続終了) を待つだけの役割で、`asyncio.create_task(client.run())` で接続終了まで待つ用途に使う。`max_datagram_frame_size` は DATAGRAM の受信サポート広告 (RFC 9221 Section 3) で、0 なら広告しない (既定 65536)。0 を指定すると低レベル設定の `enable_datagram` が False になり、受信広告だけでなくローカルの `send_datagram()` も無効化される (RFC 9221 は単方向利用を認めるが、本実装では受信と送信が連動する)。

`recv_stream_data()` は呼び出し時点で FIN 完了済みなら即時 return する。タイムアウトは idle deadline (`timeout`) と absolute deadline (`overall_timeout`。None なら `max(timeout * 6, 30)`) の 2 段構えで、どちらかに達すると `TimeoutError` を raise する。接続終了 (CONNECTION_CLOSED) を受信した場合も `TimeoutError` を raise して待機を終了する。STREAM_RESET 受信時は進捗として idle deadline が 1 回延長され、その後は idle timeout になる。コールバック内からは呼べない (`RuntimeError`)。`on_stream_data` コールバックと併用してもデータは両方に配信される。受信データはストリームごとに保持され、FIN 完了済みの即時 return ができる。FIN で正常 return したストリームの受信状態は自動破棄される (1 回限り。再呼び出しは `TimeoutError` のため避けること)。`recv_stream_data` を呼ばない使い方は `discard_recv_state(stream_id)` で明示的に解放する。

`shutdown_stream()` は低レベル `close_stream` を呼び、RESET_STREAM (RFC 9000 Section 19.4) と STOP_SENDING (Section 19.5) を送出する。双方向ストリームでは両方を送出し、単方向ストリームでは ngtcp2 がローカル単方向なら write 側 (RESET_STREAM) のみ、リモート単方向なら read 側 (STOP_SENDING) のみを shutdown する。`wait_for_stream_reset()` はピアの RESET_STREAM を待ち、そのアプリケーションエラーコードを返す。呼び出し時点で受信済みなら即時 return し、期限までに受信しない場合・接続終了時は `TimeoutError` を raise する。ngtcp2 は STOP_SENDING を受信すると、ストリームが Ready / Send 状態の場合は自動で RESET_STREAM を返す (RFC 9000 Section 3.5 の MUST。エラーコードは STOP_SENDING から複製する SHOULD。Data Sent 状態では MAY)。`shutdown_stream` はコールバック内から呼べる。`wait_for_stream_reset` はコールバック内からは呼べない (`RuntimeError`)。

### HTTP/3 (`webtransport.http3`)

`http3.Server.__init__(host, port, certfile=None, keyfile=None, idle_timeout_ns=30_000_000_000)`。

```python
# サーバーコールバック
# on_request(stream_id: int, headers: list[tuple[str, str]], addr: tuple[str, int])
# on_data(stream_id: int, data: bytes, addr: tuple[str, int])
# on_stream_end(stream_id: int, addr: tuple[str, int])
# on_stream_reset(stream_id: int, error_code: int, addr: tuple[str, int])
# on_connection_error(error_code: int, error_message: str, addr: tuple[str, int])

async def submit_response(addr: tuple[str, int], stream_id: int, headers: list[tuple[str, str]]) -> None
async def send_data(addr: tuple[str, int], stream_id: int, data: bytes, fin: bool = False) -> None
async def reset_stream(addr: tuple[str, int], stream_id: int, error_code: int = 0) -> None  # QUIC RESET_STREAM + nghttp3 通知
def initiate_key_update(addr: tuple[str, int]) -> bool  # 対象クライアントの TLS 鍵更新を開始
```

`on_stream_end` は受信した QUIC FIN の単一経路で通知する (ヘッダーと FIN が同一の QUIC STREAM_DATA で届いても 1 回だけ呼ばれる)。RESET_STREAM / STOP_SENDING で終了した場合は呼ばれず `on_stream_reset` が担う。ピアの RESET_STREAM は読み取り中断として nghttp3 へ転送され、受信途中のヘッダーブロックと未送信の応答データは破棄される (送信方向は開いたまま)。同一の受信バッチに完備した HEADERS とピア起点のリセットが並ぶ場合は、先に到着した HEADERS のコールバック (`on_request`) が `on_stream_reset` より先に呼ばれる。ピアの STOP_SENDING は書き込み側の終了として nghttp3 へ転送される (RESET_STREAM の送出は ngtcp2 が行う。RFC 9000 Section 3.5)。転送後はそのストリームへの送信が行われない (nghttp3 の SHUT_WR と、シャットダウン済みストリームの `send_data` no-op の両方で止まる)。

`http3.Client.__init__(host, port=443, idle_timeout_ns=30_000_000_000, verify_peer=True, ca_file=None, verify_callback=None)`。`connect()` は `close()` を挟まずに再度呼ぶと `RuntimeError` になる (接続済み・接続中に加え、前回の接続に使った transport が残っている間も拒否する。`close()` が完了した後は再度接続できる)。

```python
# クライアントコールバック
# on_headers(stream_id: int, headers: list[tuple[str, str]])
# on_data(stream_id: int, data: bytes)
# on_stream_end(stream_id: int)
# on_stream_reset(stream_id: int, error_code: int)
# on_connection_error(error_code: int, error_message: str)

async def request(method: str, path: str, headers: list[tuple[str, str]] | None = None, body: bytes | None = None) -> int
async def send_data(stream_id: int, data: bytes, fin: bool = False) -> None
async def reset_stream(stream_id: int, error_code: int = 0) -> None  # QUIC RESET_STREAM + nghttp3 通知
async def migrate() -> bool  # Connection Migration (ローカル UDP ソケットを差し替える)
def initiate_key_update() -> bool  # TLS 鍵更新 (RFC 9001 Section 6) を開始
```

`request()` は `:method` `:path` `:scheme` `:authority` の擬似ヘッダーを自動で付与する。未接続の場合、ストリームを開けなかった場合 (同時ストリーム数の上限到達・ハンドシェイク未完了・接続クローズ直後)、リクエストの登録に失敗した場合は -1 を返す (登録に失敗した場合は開設済みの QUIC ストリームをリセットしてから返す)。
`request()` はヘッダー送信からリクエスト終端 (fin) までを一連で行い、`body` を省略しても空ボディで終端する。呼び出し後に同じストリームへ `send_data` しても送出されない。分割送りは低レベル `Connection.submit_request` / `Connection.send_data` を使う (HTTP/3 には HTTP/2 の END_STREAM フラグが無く、終端は fin で表現する。RFC 9114 Appendix A.2)。
`http3.Client` / `http3.Server` の `send_data` は生の入力バイト数が 1 MiB 超なら `ValueError` を送出する (接続・addr が未確立のときは送信しないため例外にならない)。`http3.Client.request` の `body` も 1 MiB 超なら、ヘッダーを送出する前に `ValueError` を送出する。`http3.Client` も `http3.Server` と同様に、ピアの RESET_STREAM を読み取り中断として nghttp3 へ転送し、受信途中のヘッダーブロックと未送信のリクエストデータを破棄する (送信方向は開いたままなので、`reset_stream` を高レベル層が自動で返送することはない)。同一の受信バッチに完備した HEADERS とピア起点のリセットが並ぶ場合は、先に到着した HEADERS のコールバック (`on_headers`) が `on_stream_reset` より先に呼ばれる。ピアの STOP_SENDING も同様に書き込み側の終了として nghttp3 へ転送し、以後そのストリームへの送信は行われない。

### HTTP/2 (`webtransport.http2`)

`http2.Server.__init__(host, port, certfile, keyfile)` (証明書は必須、ALPN は `h2` 固定)。サーバーのコールバックは `ResponseWriter` を受け取る。

```python
# on_request(stream_id: int, headers: list[tuple[str, str]], response_writer: ResponseWriter)
# on_data(stream_id: int, data: bytes, response_writer: ResponseWriter)
# on_stream_end(stream_id: int, response_writer: ResponseWriter)

# ResponseWriter のメソッド
async def send_headers(stream_id: int, headers: list[tuple[str, str]]) -> None
async def send_data(stream_id: int, data: bytes, end_stream: bool = False) -> None
async def drain() -> None  # 送信待ちフレームを空になるまで送出する
```

`on_stream_end` はリクエストボディ終端 (END_STREAM) の受信で通知する。ボディなしのリクエスト (HEADERS に END_STREAM) でも呼ばれる。RESET_STREAM で終了した場合は呼ばれない。

`http2.Client.__init__(host, port=443, verify_peer=True)`。`connect()` は `close()` を挟まずに再度呼ぶと `RuntimeError` になる (接続済み・接続中に加え、前回の接続に使った transport が残っている間も拒否する。`close()` が完了した後は再度接続できる)。コールバックは `on_headers` / `on_data` / `on_stream_end`。`request()` は http3 と同形で、`send_data(stream_id, data, eof=False)` のみ引数名が異なる (http3 は `fin`)。

`http2.Client` / `ResponseWriter` の `send_data` は data が 1 MiB 超なら `ValueError` を送出する (`http2.Client` は接続が未確立のときは送信しないため例外にならない)。`http2.Client.request` の `body` も 1 MiB 超なら、ヘッダーを送出する前に `ValueError` を送出する。

## Sans I/O API

I/O を一切行わず、「受信バイト列を入れる → イベントを取り出す → 送信バイト列を取り出す」の 3 段で回す。asyncio 以外のイベントループ (スレッド、trio、独自ループなど) と組み合わせるときに使う。

### QUIC (`quic.Connection`)

`receive` / `send_stream_data` / `send_datagram` / `accept` は、生の入力が 1 MiB 超なら `ValueError` を送出する (C++ 側へのコピー前のローカル検査)。`Config` の `session_ticket` / `early_transport_params` も同じ上限を持つ。

```python
# 生成
Connection.create_client(config: Config, local_addr: tuple[str, int], remote_addr: tuple[str, int]) -> Connection
Connection.create_server(config: Config) -> Connection
Connection.accept(config: Config, initial_packet: bytes, local_addr: tuple[str, int], remote_addr: tuple[str, int]) -> Connection

# 入出力
def receive(data: bytes, local_addr: tuple[str, int], remote_addr: tuple[str, int]) -> ReceiveResult  # 受理 / 破棄 / 終了を区別する。所属判定にバイト数を使わないこと
def send() -> Packet | None  # 1 回の呼び出しで 1 パケット
def next_event() -> Event | None

# タイマー (QUIC のみに存在する)
def get_timeout() -> int | None  # 次のタイムアウトまでのナノ秒
def handle_timeout() -> None

# 操作
def open_stream(bidirectional: bool = True) -> int
def send_stream_data(stream_id: int, data: bytes, fin: bool = False) -> None
def has_pending_stream_data(stream_id: int) -> bool  # QUIC 層へ書き込み済みで未送信のストリームデータがあるか
def send_datagram(data: bytes) -> None
def reset_stream(stream_id: int, error_code: int = 0) -> None
def stop_sending(stream_id: int, error_code: int = 0) -> None
def close_stream(stream_id: int, error_code: int = 0) -> None  # RESET_STREAM + STOP_SENDING
def close(error_code: int = 0, reason: str = "") -> None
def initiate_migration(local_addr: tuple[str, int], remote_addr: tuple[str, int]) -> bool

# ストリーム / コネクション制御
streams_bidi_left -> int | None  # 開設可能な残り双方向ストリーム数
streams_uni_left -> int | None  # 開設可能な残り単方向ストリーム数
def keep_alive_timeout(timeout_ns: int) -> None  # keep-alive タイムアウト (UINT64_MAX で無効化)
def initiate_key_update() -> bool  # 鍵更新 (Sans I/O)
def extend_max_offset(datalen: int) -> None  # コネクション全体のフロー制御拡張
def extend_max_stream_offset(stream_id: int, datalen: int) -> bool  # ストリームのフロー制御拡張
def extend_max_streams_bidi(n: int) -> None
def extend_max_streams_uni(n: int) -> None

# 0-RTT / 状態
def export_session_ticket() -> bytes
def export_0rtt_transport_params() -> bytes
def is_early_data_accepted() -> bool
def was_early_data_attempted() -> bool
def is_established() -> bool
def is_closed() -> bool
def is_handshake_completed() -> bool
def get_connection_id() -> bytes

# 接続統計 (プロパティ。取得前は None)
latest_rtt -> int | None  # 最新 RTT (ナノ秒)
min_rtt -> int | None
smoothed_rtt -> int | None
rttvar -> int | None
cwnd -> int | None  # 輻輳ウィンドウ (バイト)
ssthresh -> int | None
bytes_in_flight -> int | None  # 送信中で未 ACK のバイト数
pkt_sent -> int | None
bytes_sent -> int | None
pkt_recv -> int | None  # 破棄パケット除外
bytes_recv -> int | None
pkt_lost -> int | None  # PMTUD パケット除外
bytes_lost -> int | None
ping_recv -> int | None  # 受信 PING フレーム数
pkt_discarded -> int | None
pto -> int | None  # プローブタイムアウト
cwnd_left -> int | None  # 輻輳ウィンドウ残量
max_data_left -> int | None  # コネクション全体のフロー制御残量
def max_stream_data_left(stream_id: int) -> int | None
def stream_loss_count(stream_id: int) -> int | None
send_quantum -> int | None
path_max_tx_udp_payload_size -> int | None

# 接続状態・エラー・ピア情報 (プロパティ。取得前は None)
error_code -> int | None  # コネクションエラーコード
reason -> str | None  # コネクションエラーの理由
tls_error -> int  # ngtcp2 が記録した TLS 内部エラー (無ければ 0)
tls_alert -> int  # TLS アラート (無ければ 0)
remote_max_idle_timeout -> int | None
remote_max_udp_payload_size -> int | None
remote_initial_max_data -> int | None
remote_initial_max_stream_data_bidi_local -> int | None
remote_initial_max_stream_data_bidi_remote -> int | None
remote_initial_max_stream_data_uni -> int | None
remote_initial_max_streams_bidi -> int | None
remote_initial_max_streams_uni -> int | None
remote_max_datagram_frame_size -> int | None
remote_reset_stream_at -> bool | None  # ピアが reset_stream_at transport parameter を送信したか
local_max_idle_timeout -> int
local_max_udp_payload_size -> int
local_initial_max_data -> int
local_initial_max_stream_data_bidi_local -> int
local_initial_max_stream_data_bidi_remote -> int
local_initial_max_stream_data_uni -> int
local_initial_max_streams_bidi -> int
local_initial_max_streams_uni -> int
local_max_datagram_frame_size -> int
negotiated_version -> int  # ネゴシエーションされた QUIC バージョン (未確定なら 0)
client_chosen_version -> int
in_closing_period -> bool
in_draining_period -> bool
scid -> list[bytes]  # 送信元接続 ID 一覧
active_dcid -> list[bytes]  # アクティブな宛先接続 ID 一覧 (ハンドシェイク完了前は空)
```

`send()` の戻り値 `Packet` は `data` / `local_host` / `local_port` / `remote_host` / `remote_port` を持つ。基本ループは次の形。

```python
# 受信したデータグラムを供給し、イベントを処理し、送信すべきパケットを吐き出す
connection.receive(udp_payload, local_addr, remote_addr)

while (event := connection.next_event()) is not None:
    if event.type == quic.EventType.STREAM_DATA:
        ...  # event.stream_id / event.data / event.fin / event.offset

packet = connection.send()
if packet is not None:
    sock.sendto(packet.data, (packet.remote_host, packet.remote_port))

# タイマー処理 (イベントループ側で定期的に呼ぶ)
timeout = connection.get_timeout()
if timeout is not None and timeout <= 0:
    connection.handle_timeout()
```

`send()` は 1 回の呼び出しで 1 パケットだけ返す。`None` になるまでループで drain せず、受信・タイマーのたびに 1 回ずつ呼ぶこと (asyncio 実装がこのパターンを採っている)。

### WebTransport over HTTP/3 (`h3.Session`)

QUIC 層を持たないため、`quic.Connection` と結線して使う。公開メソッドは次のとおり。

```python
Session.create_client(config: Config) -> Session
Session.create_server(config: Config) -> Session

# QUIC 層との入出力
def receive_stream_data(stream_id: int, data: bytes, fin: bool = False) -> int
def receive_datagram(data: bytes) -> None
def get_streams_to_send() -> list[tuple[int, bytes, bool]]  # (stream_id, data, fin)
def get_datagrams_to_send() -> list[bytes]

# 制御ストリームの結び付け (QUIC 側で単方向ストリームを 3 本開いて割り当てる)
def get_required_streams() -> list[tuple[str, bool]]  # (名前, bidirectional)  # false = 単方向
def bind_control_stream(stream_id: int) -> None
def bind_qpack_encoder_stream(stream_id: int) -> None
def bind_qpack_decoder_stream(stream_id: int) -> None

# セッション
def connect(stream_id: int, url: str, origin: str = "") -> bool  # クライアント
def accept_session(stream_id: int) -> bool  # サーバー
def reject_session(stream_id: int, status_code: int) -> None
def close_session(session_id: int, error_code: int = 0, error_message: str = "") -> None
def is_closed() -> bool  # 接続エラー時のみ真 (GOAWAY 受信では真にならず、セッションを継続できる)
def is_webtransport_ready() -> bool  # 対向 SETTINGS で WebTransport over HTTP/3 が有効か (クライアント用)
def get_session_ids() -> list[int]
def get_session_streams(session_id: int) -> list[StreamInfo]

# ストリーム / データグラム
def open_stream(session_id: int, stream_id: int, is_unidirectional: bool) -> bool
def send_stream_data(stream_id: int, data: bytes, fin: bool = False) -> None
def send_datagram(session_id: int, data: bytes) -> None
def close_stream(stream_id: int, error_code: int = 0) -> int  # 戻り値はセッション ID (復元不可なら -1)
def reset_stream(stream_id: int, error_code: int = 0) -> None  # エラーコードをリマップしてから close_stream する
def map_send_error_code(stream_id: int, error_code: int) -> int  # 送信時のエラーコードをワイヤ用に変換 (データストリームは WT_APPLICATION_ERROR へリマップ)
def shutdown_stream_write(stream_id: int) -> None  # 書き込み側をシャットダウン (以後の send_stream_data は no-op。受信方向は生存したまま)

# ストリーム状態 (None はコネクションが無いか閉じている場合。0 / 1 はストリームの状態)
def stream_writable(stream_id: int) -> int | None  # 1 書き込み可 / 0 書き込み不可
def stream_flushed(stream_id: int) -> int | None  # 1 受け渡し済み / 0 未了 (存在しないストリームは 1)
def stream_wt_session_id(stream_id: int) -> int | None  # ストリームが存在しない場合・WT データストリームでない場合も None

# フロー制御
def block_stream(stream_id: int) -> None
def unblock_stream(stream_id: int) -> bool
def max_concurrent_streams(n: int) -> None
def set_max_client_streams_bidi(max_streams: int) -> None  # サーバー (リクエストストリーム受け入れ前)

# イベント
def next_event() -> Event | None
```

`close_stream` は nghttp3 へのストリーム終了通知で、戻り値はリセットされたストリームが属するセッション ID (復元できない場合は -1)。アプリデータを受信していなくても WT ヘッダーを解析済みなら復元できる。`reset_stream` は `map_send_error_code` でワイヤ用のエラーコードに変換してから `close_stream` を呼ぶ (データストリームのアプリコードは WT_APPLICATION_ERROR レンジへ載せ替えられる。draft-ietf-webtrans-http3-17 Section 4.4)。QUIC RESET_STREAM の送出は asyncio ラッパーの `reset_stream` が QUIC 層への通知と合わせて行う (Sans I/O で直接使う場合は `quic.Connection.reset_stream()` を自分で呼ぶ)。`shutdown_stream_write` は nghttp3 に書き込み側の終了を伝える (以後の `send_stream_data` は no-op になり、受信方向は生存したまま)。ピアの STOP_SENDING を転送する用途で使う。このとき QUIC RESET_STREAM の送出は、STOP_SENDING の受信に対する ngtcp2 の処理として行われる (RFC 9000 Section 3.5)。`connect` の `origin` は Origin ヘッダー値で、空文字なら付与しない。

`Config` のプロパティは `max_field_section_size` / `qpack_max_dtable_capacity` / `qpack_blocked_streams` / `wt_pre_accept_buffer_limit` / `is_server` / `allowed_origins`。`allowed_origins` は許可オリジンリストで、空リスト (未設定) なら全オリジンを受理する。`wt_pre_accept_buffer_limit` は受理前 WebTransport データストリーム 1 本あたりの累計受信バイト上限 (既定 65536) で、超過したストリームは WT_BUFFERED_STREAM_REJECTED で拒否される。

`Event` のフィールドは `type` / `session_id` / `stream_id` / `data` / `error_code` / `error_message` / `status_code` (SESSION_REJECTED でのみ意味を持つ。他イベントでは 0) / `headers` (SESSION_READY でのみ意味を持つ受信 CONNECT ヘッダー。疑似ヘッダーを含む。他イベントでは空)。`StreamInfo` (セッションに属するストリーム情報) のフィールドは `stream_id` / `session_id` / `is_unidirectional` / `is_incoming` / `is_write_registered`。

結線パターン: `get_streams_to_send()` の結果を `quic.Connection.send_stream_data()` へ、`get_datagrams_to_send()` を `quic.Connection.send_datagram()` へ流す。逆方向は QUIC の `STREAM_DATA` / `DATAGRAM` イベントを `receive_stream_data()` / `receive_datagram()` へ渡す。

`receive_stream_data` / `receive_datagram` / `send_stream_data` / `send_datagram` は生の入力が 1 MiB 超なら `ValueError` を送出する (C++ 側へのコピー前のローカル検査。高レベル `Client` / `Server` の `send_stream_data` / `send_datagram` も同じ上限を持つ)。上限はバイト列の長さで数えるため、受信側は Quarter Stream ID (データグラム) やストリーム種別とセッション ID (ストリーム) を含むワイヤ長で判定し、送信側はペイロード長で判定する。ワイヤ長にヘッダが加わる受信側の方が厳しくなる。

`reject_session` は `status_code` が 200-599 の範囲外なら `ValueError` を送出する (1xx は中間応答であり拒否応答ではない。RFC 9110 Section 15.2)。クライアントは 1xx 中間応答を無視して最終応答を待ち、最終応答が非 2xx の場合のみ SESSION_REJECTED を発火する。

### HTTP/3 (`http3.Connection`)

`h3.Session` と同様に QUIC 層と `receive_stream_data()` / `get_streams_to_send()` で結線する。

`receive_stream_data` / `send_data` は生の入力が 1 MiB 超なら `ValueError` を送出する (C++ 側へのコピー前のローカル検査)。

```python
Connection.create_client(config: Config) -> Connection
Connection.create_server(config: Config) -> Connection

# QUIC 層との入出力
def receive_stream_data(stream_id: int, data: bytes, fin: bool = False) -> int
def get_streams_to_send() -> list[tuple[int, bytes, bool]]  # (stream_id, data, fin)
def get_required_streams() -> list[tuple[str, bool]]  # (名前, bidirectional)  # false = 単方向
def bind_control_stream(stream_id: int) -> None
def bind_qpack_encoder_stream(stream_id: int) -> None
def bind_qpack_decoder_stream(stream_id: int) -> None

# リクエスト / レスポンス
def submit_request(stream_id: int, headers: list[tuple[str, str]]) -> bool
def submit_response(stream_id: int, headers: list[tuple[str, str]]) -> bool
def send_data(stream_id: int, data: bytes, fin: bool = False) -> None
def reset_stream(stream_id: int, error_code: int = 0) -> None
def close_stream(stream_id: int, error_code: int = 0x0100) -> None  # QUIC ストリーム終了を nghttp3 に通知 (既定 H3_NO_ERROR)
def goaway() -> None  # GOAWAY を送信 (GOAWAY ID は nghttp3 が算出する)
drained -> bool | None  # ドレイン状態か (サーバーのみ。コネクションが無いか閉じている場合は None)

# 送信側拡張
def submit_trailers(stream_id: int, headers: list[tuple[str, str]]) -> bool  # トレーラ
def submit_info(stream_id: int, headers: list[tuple[str, str]]) -> bool  # 1xx レスポンス (サーバーのみ)
def submit_shutdown_notice() -> bool  # graceful shutdown の開始通知 (サーバーのみ)
def shutdown_stream_write(stream_id: int) -> None  # 書き込み側シャットダウン

# 優先度制御 (RFC 9218)
def stream_priority(stream_id: int) -> tuple[int, bool] | None  # ストリームの優先度 (サーバーのみ)
def client_stream_priority(stream_id: int, urgency: int, incremental: bool) -> bool
def server_stream_priority(stream_id: int, urgency: int, incremental: bool) -> bool

# ストリーム状態 / フロー制御
def shutdown_stream_read(stream_id: int) -> None  # 読み取り側シャットダウン (イベントは push しない。QPACK の Stream Cancellation を送出し得る)
def stream_writable(stream_id: int) -> int | None  # 1 書き込み可 / 0 書き込み不可
def stream_flushed(stream_id: int) -> int | None  # 1 受け渡し済み / 0 未了
def frame_payload_left(stream_id: int) -> int | None  # 受信中フレームのペイロード残量
def block_stream(stream_id: int) -> None
def unblock_stream(stream_id: int) -> bool
def max_concurrent_streams(n: int) -> None
def set_max_client_streams_bidi(max_streams: int) -> None  # サーバー (リクエストストリーム受け入れ前)
def next_event() -> Event | None
```

モジュール関数 `parse_priority(value: str) -> tuple[int, bool] | None` は RFC 9218 の Priority ヘッダー値を (urgency, incremental) にパースする。out-of-range の urgency と boolean でない incremental は RFC 9218 Section 4.1 に従い無視され、デフォルト値 (3, False) になる。辞書として解釈できない値は None になる。

### HTTP/2 (`http2.Connection`)

`receive(data: bytes) -> int` / `send() -> bytes | None` / `want_write() -> bool` の TCP バイトストリーム型。

`receive` / `send_data` / `ping` は生の入力が 1 MiB 超なら `ValueError` を送出する (`ping` の `opaque_data` は 8 バイト固定という別の検証も持つ)。

```python
Connection.create_client(config: Config) -> Connection
Connection.create_server(config: Config) -> Connection

def receive(data: bytes) -> int
def send() -> bytes | None
def want_write() -> bool  # 送信待ちデータがあるか

def submit_request(headers: list[tuple[str, str]]) -> int  # 返り値は stream_id
def submit_response(stream_id: int, headers: list[tuple[str, str]]) -> None
def send_data(stream_id: int, data: bytes, eof: bool = False) -> None
def reset_stream(stream_id: int, error_code: int = 0) -> None
def goaway(error_code: int = 0) -> None
def ping(opaque_data: bytes = b'') -> None  # 8 バイト固定。省略時はゼロ 8 バイト
def terminate_session(error_code: int = 0, last_stream_id: int = 0) -> bool  # GOAWAY を送って即時終了
def set_local_window_size(stream_id: int, window_size: int) -> bool  # ローカルウィンドウの動的変更
def submit_trailer(stream_id: int, headers: list[tuple[str, str]]) -> bool
def submit_priority_update(stream_id: int, urgency: int, incremental: bool) -> bool
def change_extpri_stream_priority(stream_id: int, urgency: int, incremental: bool) -> bool
def next_event() -> Event | None

# セッション状態 (プロパティ)
remote_settings -> dict[str, int] | None  # ピアの SETTINGS
local_settings -> dict[str, int] | None
local_window_size -> int | None  # コネクションのローカル (受信側) ウィンドウ残量
effective_recv_data_length -> int | None  # WINDOW_UPDATE 未送信の受信 DATA バイト数
request_allowed -> bool | None  # 新しいリクエストを送信できるか
def stream_local_window_size(stream_id: int) -> int | None
def stream_effective_recv_data_length(stream_id: int) -> int | None
def stream_local_close(stream_id: int) -> bool | None  # ローカル側が half-closed か
def stream_remote_close(stream_id: int) -> bool | None
```

モジュール関数 `get_version()` は nghttp2-v2 のバージョンを、`select_alpn(client_protocols: list[str]) -> str | None` は h2 / http/1.1 の優先順で ALPN を選択する。

nghttp2-v2 では次が使えない (v1 から削除された)。`Connection` の送信側 (リモート) ウィンドウを観測する API (`remote_window_size` / `stream_remote_window_size`) と送信キューのフレーム数 (`outbound_queue_size`)、Server Push (`submit_push_promise`)、WINDOW_UPDATE / PUSH_PROMISE / PRIORITY_UPDATE / 受信 PING のイベントがある。`http2.EventType` に `WINDOW_UPDATE` / `PUSH_PROMISE` / `PRIORITY_UPDATE` は無く、`PING` イベントは ACK の受信時のみ届く (受信 PING はライブラリが自動で ACK を返す)。`remote_settings` / `local_settings` の `max_header_list_size` は nghttp2-v2 がローカルの上限を管理しないため常に 4294967295 になり、`max_frame_size` は 16384 固定になる。

### WebTransport over HTTP/2 (`h2.Session`)

`http2.Connection` と同じ TCP バイトストリーム型。`Config` は http2.Config の `initial_window_size` / `max_concurrent_streams` / `max_frame_size` / `max_header_list_size` / `is_server` を持ち、`no_rfc7540_priorities` は持たない (WebTransport 用の SETTINGS を送るため RFC 7540 優先度は常に無効)。WebTransport 用の項目は `wt_initial_max_data` / `wt_initial_max_stream_data` / `wt_initial_max_streams_bidi` / `wt_initial_max_streams_uni` / `wt_pre_accept_buffer_limit` / `wt_max_capsule_payload_size` / `allowed_origins` の 7 項目。

```python
Session.create_client(config: Config) -> Session
Session.create_server(config: Config) -> Session

def receive(data: bytes) -> int
def send() -> bytes | None
def want_write() -> bool

def connect(url: str, origin: str = "") -> int  # クライアント。返り値は session_id
def is_webtransport_ready() -> bool  # 対向 SETTINGS で WebTransport over HTTP/2 が有効か
def accept_session(session_id: int) -> bool  # サーバー
def reject_session(session_id: int, status_code: int) -> None
def open_stream(session_id: int, is_unidirectional: bool) -> int
def send_stream_data(session_id: int, stream_id: int, data: bytes, fin: bool = False) -> None
def reset_stream(session_id: int, stream_id: int, error_code: int) -> None
def stop_sending(session_id: int, stream_id: int, error_code: int) -> None
def send_datagram(session_id: int, data: bytes) -> None
def close_session(session_id: int, error_code: int = 0, error_message: str = "") -> None
def drain_session(session_id: int) -> None
def next_event() -> Event | None
def is_closed() -> bool
def get_session_ids() -> list[int]
def get_stream_ids(session_id: int) -> list[int]  # セッションに属するストリーム ID
def get_send_credit(session_id: int) -> int  # セッションレベルの送信可能残量 (観測専用。未知 ID は 0)
```

`reset_stream` / `stop_sending` は `stream_id` が 2^62 以上なら `ValueError` を送出する。範囲内でも存在しないストリーム ID へは送出せず、セッションも閉じない。`reset_stream` の Reliable Size は常に送信済みバイト数になる。`stop_sending` の送出後は同じストリームへ WT_MAX_STREAM_DATA を送出しない (draft-ietf-webtrans-http2-16 Section 6.6 の MUST NOT。HTTP/2 の順序保証により冗長な WT_MAX_STREAM_DATA が不要なためである)。同じストリームへ複数回呼んでも WT_STOP_SENDING は 1 回だけ送出される (Section 6.3 の MUST NOT。2 回目以降は存在しないストリーム ID への送出と同じく黙って無視する。2^62 以上の stream_id は 2 回目以降も `ValueError` になる)。停止要求後もピアからのデータは `STREAM_DATA` イベントとして届き続け (ピアが WT_RESET_STREAM を返すまで)、クレジットの補充だけが止まるため、ピアは残クレジットを使い切ると WT_STREAM_DATA_BLOCKED (Section 6.9 の SHOULD で、送出は必須ではない) を送って待つ。`receive` / `send_stream_data` / `send_datagram` は生の入力が 1 MiB 超なら `ValueError` を送出する (C++ 側へのコピー前のローカル検査)。`reject_session` は `session_id` が 0 以下なら `ValueError` を送出する (クライアントセッションでは no-op)。応答の submit / 送出に失敗した場合は ERROR イベントを発火する (送出失敗は次に `send()` / `receive()` を呼んだ時に観測される。低レベル `next_event()` のみ。高レベル `Server` / `Client` は `WtErrorCode.WT_FLOW_CONTROL_ERROR` 以外の ERROR を `on_error` に渡さない)。

`h2.WtErrorCode` は WebTransport over HTTP/2 のエラーコード (draft-ietf-webtrans-http2-16 Section 3.4) を公開する。`WT_FLOW_CONTROL_ERROR = 0x50` / `WT_STREAM_STATE_ERROR = 0x51` / `WT_ERROR = 0x52` で、draft-16 ではいずれも 0xTBD のプレースホルダである (値が確定したら定数を更新する)。`h2.Event.error_code` は plain int で届くため、比較は `h2.WtErrorCode.WT_ERROR.value` のように `.value` を取る。`Server.on_error` / `Client.on_error` に渡るのは `WT_FLOW_CONTROL_ERROR` のみで、`WT_STREAM_STATE_ERROR` はセッション終了 (`on_session_closed`) として観測する。

## Config の主要デフォルト値

Sans I/O API はモジュールごとの `Config` で設定する。主要なもの:

- `quic.Config`: `max_streams_bidi=100` / `max_streams_uni=100` / `max_data=1048576` / `max_stream_data_bidi_local=262144` / `max_stream_data_bidi_remote=262144` / `max_stream_data_uni=262144` / `idle_timeout_ns=30_000_000_000` / `verify_peer=False` / `enable_datagram=True` / `max_datagram_frame_size=65536` / `enable_reset_stream_at=True` / `enable_early_data=True` / `alpn_protocols=[]` / `server_name=""` / `cert_file=""` / `key_file=""` / `ca_file=""` / `verify_callback=None` / `session_ticket=b""` / `early_transport_params=b""` (`session_ticket` / `early_transport_params` は 1 MiB 超を設定すると `ValueError`)
- `http3.Config`: `max_field_section_size=65536` / `qpack_max_dtable_capacity=4096` / `qpack_blocked_streams=100` / `enable_webtransport=False` / `enable_h3_datagram=False` / `is_server=False`
- `h3.Config`: `max_field_section_size=65536` / `qpack_max_dtable_capacity=4096` / `qpack_blocked_streams=100` / `wt_pre_accept_buffer_limit=65536` / `is_server=False` / `allowed_origins=[]`
- `http2.Config`: `initial_window_size=65535` / `max_concurrent_streams=100` / `max_frame_size=16384` / `max_header_list_size=65536` / `is_server=False` / `no_rfc7540_priorities=True`
- `h2.Config`: `initial_window_size=65535` / `max_concurrent_streams=100` / `max_frame_size=16384` / `max_header_list_size=65536` / `is_server=False` (`no_rfc7540_priorities` は無い) / `wt_initial_max_data=1048576` / `wt_initial_max_stream_data=262144` / `wt_initial_max_streams_bidi=100` / `wt_initial_max_streams_uni=100` / `wt_pre_accept_buffer_limit=65536` / `wt_max_capsule_payload_size=1048576` / `allowed_origins=[]`。初期フロー制御値に 2^32 以上を設定するとセッション生成時に `ValueError` になる (SETTINGS が uint32 のため)。`allowed_origins` が空なら Origin 検証を行わない

## イベント型 (EventType)

`next_event()` が返す `Event` は `type` フィールドで分岐する。

- `quic.EventType`: `HANDSHAKE_COMPLETED` / `CONNECTION_CLOSED` / `STREAM_DATA` / `STREAM_OPENED` / `STREAM_CLOSED` / `STREAM_RESET` / `STOP_SENDING` / `DATAGRAM` / `SESSION_TICKET` / `EARLY_DATA_REJECTED` / `PATH_VALIDATED` / `PATH_VALIDATION_FAILED`
- `http3.EventType`: `HEADERS` / `DATA` / `STREAM_END` / `GO_AWAY` / `RESET_STREAM` / `STOP_SENDING` / `INFORMATIONAL` / `TRAILERS` / `ERROR`
- `h3.EventType`: `SESSION_READY` / `SESSION_CLOSED` / `SESSION_REJECTED` / `STREAM_DATA` / `STREAM_CLOSED` / `RESET_STREAM` / `STOP_SENDING` / `DATAGRAM` / `ERROR` / `GOAWAY`
- `http2.EventType`: `HEADERS` / `DATA` / `STREAM_END` / `STREAM_RESET` / `GO_AWAY` / `SETTINGS` / `PING` (PING ACK の受信のみ) / `INFORMATIONAL` / `TRAILERS`
- `h2.EventType`: `SESSION_READY` / `SESSION_CLOSED` / `SESSION_DRAINING` / `SESSION_REJECTED` / `STREAM_DATA` / `STREAM_RESET` / `STOP_SENDING` / `DATAGRAM` / `ERROR` / `GOAWAY`

`Event` の主なフィールド: `quic.Event` は `stream_id` / `data` / `fin` / `error_code` / `reason` / `offset` (STREAM_DATA のストリーム上オフセット。他イベントでは 0)。`STOP_SENDING` は `error_code` にピアが送ったアプリケーションエラーコードを持つ (RFC 9000 Section 19.5)、`h3.Event` は `session_id` / `stream_id` / `data` / `error_code` / `error_message` / `status_code` (SESSION_REJECTED でのみ意味を持つ。他イベントでは 0) / `goaway_id` (GOAWAY でのみ意味を持つ。他イベントでは 0。RFC 9114 Section 7.2.6 のとおりクライアント→サーバー方向では push ID、サーバー→クライアント方向ではクライアントが開始した要求の識別子) / `headers` (SESSION_READY でのみ意味を持つ受信 CONNECT ヘッダー。疑似ヘッダーを含む。他イベントでは空)、`h2.Event` は `session_id` / `stream_id` / `data` / `error_code` / `error_message` / `fin` / `status_code` (SESSION_REJECTED でのみ意味を持つ。他イベントでは 0) / `headers` (SESSION_READY でのみ意味を持つ。疑似ヘッダー `:status` 等を含む。他イベントでは空) / `last_stream_id` (GOAWAY でのみ意味を持つ。他イベントでは 0)。`SESSION_REJECTED` は非 2xx 応答によるセッション拒否通知で、`SESSION_CLOSED` (確立後の終了) とは意味論が異なる。`http3.Event` は `stream_id` / `headers` / `data` / `error_code` / `push_id` (`HEADERS` のうち `:status` が 1xx のものは `INFORMATIONAL`、`:status` を持たない終端 HEADERS は `TRAILERS` として届く)、`http2.Event` は `stream_id` / `headers` / `data` / `error_code` / `last_stream_id` / `opaque_data` (PING ACK の 8 バイト。他イベントでは空) / `ping_rtt_ns` (PING ACK の RTT (ナノ秒)。他イベントでは 0)。`http2.Event` でも `:status` が 1xx の HEADERS は `INFORMATIONAL`、`:status` も `:method` も持たない終端 HEADERS は `TRAILERS` として届く。

## 注意点

- `verify_peer` のデフォルトが層で異なる。asyncio の `Client` は `verify_peer=True`、Sans I/O の `quic.Config` は `verify_peer=False`。Sans I/O API を直接使うときは明示的に有効にすること
- `open_stream()` の引数名とデフォルトが層で異なる。`quic` は `bidirectional: bool = True`、WebTransport の `Client` は `unidirectional: bool = False` (デフォルトは双方向)、統一サーバーの `Session` は `unidirectional: bool = True` (デフォルトは単方向。HTTP/3 の双方向指定は `NotImplementedError`)。Sans I/O の `h3.Session` / `h2.Session` の `open_stream` はデフォルト値を持たず `is_unidirectional` を必ず指定する
- タイマー API (`get_timeout()` / `handle_timeout()`) があるのは `quic.Connection` のみ。`http3` / `h3` / `http2` / `h2` の Sans I/O クラスには無い
- 例外クラスは層ごとの `exceptions` サブモジュールに定義する (`webtransport.quic.exceptions` / `http2` / `http3` / `h2` / `h3`)。基底は `webtransport.exceptions.WebTransportError` で、接続の期限切れは `ConnectTimeoutError`、接続前の失敗は `ConnectFailedError`。`Client.connect()` は Config の上限値を超えた場合に素の `ValueError` も送出する)。`Server.start()` も Config の上限値超えで `ValueError` になる。それ以外の生成系ファクトリの失敗は `RuntimeError` (ただし `h2.Session.create_client` / `create_server` は Config の上限値超えで `ValueError`)
- asyncio ラッパーの未接続時操作は `run()` だけが `RuntimeError` になる。`send_stream_data` / `send_datagram` は黙って破棄され、`open_stream` は -1 を返し、`reset_stream` などは何もしない (例外にしない。接続前に呼んでも落ちない)
- `h2.CapsuleType` (Capsule Protocol の型定数) は再エクスポートされていない。必要なら `from webtransport.webtransport_ext.h2 import CapsuleType` を使う

## サンプルコード

リポジトリの `examples/` に全モジュールの動くサンプルがある。

- `examples/webtransport/h3_server.py` / `h3_client.py`: WebTransport over HTTP/3 のエコーサーバーとクライアント
- `examples/webtransport/h2_server.py` / `h2_client.py`: WebTransport over HTTP/2 のエコーサーバーとクライアント
- `examples/quic/server.py` / `client.py`: QUIC 単体のエコーサーバーとクライアント
- `examples/http3/server.py` / `client.py`: HTTP/3 の最小サーバーと GET クライアント
- `examples/http2/server.py` / `client.py`: HTTP/2 の最小サーバーと GET クライアント
