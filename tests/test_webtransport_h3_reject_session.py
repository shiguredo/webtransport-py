"""WebTransport over HTTP/3 の非 2xx 応答受信時のセッション ID 削除テスト

サーバーが CONNECT リクエストを拒否 (非 2xx 応答) した場合、クライアントの
session_ids_ にセッション ID が残り続け、拒否されたセッション ID 宛の
send_datagram がデータグラムを送出してしまう問題の修正を検証する。
nghttp3 は非 2xx 応答を受信した CONNECT ストリームを reset するため
end_stream コールバックが発火せず、既存の FIN 経路では削除されない。
"""

import pytest
from conftest import (
    _connect_session,
    _create_session_pair,
    _drain_events,
    _encode_varint,
    _pump,
    _setup_connect,
)

from webtransport import h3

# QPACK 静的テーブル index 24 は :status 103 (RFC 9204 Appendix A)
_QPACK_STATUS_103 = b"\x00\x00\xd8"


def _encode_headers_frame(qpack_block: bytes) -> bytes:
    """HEADERS フレーム (Type 0x01) のワイヤバイト列を組み立てる"""
    return b"\x01" + _encode_varint(len(qpack_block)) + qpack_block


@pytest.mark.parametrize(
    "status_code",
    [403, 302, 500],
    ids=["forbidden", "redirect", "server_error"],
)
def test_client_non_2xx_response_removes_session_id(status_code: int) -> None:
    """非 2xx 応答でクライアントの session_ids_ からセッション ID が削除されることを確認

    サーバーが CONNECT リクエストを非 2xx (403 / 302 / 500) で拒否した場合、
    クライアントの session_ids_ にセッション ID が残り続けるのが問題であり、
    非 2xx 応答受信時に削除されることを検証する (draft-ietf-webtrans-http3-17
    Section 3.2)。
    """
    client, server = _create_session_pair()
    assert client.connect(0, "https://localhost/webtransport") is True
    headers = _setup_connect(client, server, 0)
    server.receive_stream_data(0, headers, False)
    assert server.get_session_ids() == [0]

    # サーバーが非 2xx で拒否する
    server.reject_session(0, status_code)
    _pump(server, client)

    # クライアントの session_ids_ から削除されている
    assert client.get_session_ids() == []


@pytest.mark.parametrize(
    "status_code",
    [403, 302, 500],
    ids=["forbidden", "redirect", "server_error"],
)
def test_client_non_2xx_response_send_datagram_ignored(status_code: int) -> None:
    """拒否されたセッション ID 宛の send_datagram がデータグラムを送出しないことを確認

    拒否されたセッションは確立されていない (draft-ietf-webtrans-http3-17
    Section 3.2) ため、楽観的送信 (Section 4) の枠を超えて送信が継続する
    経路を塞ぐ。削除後は session_ids_ のメンバーシップ確認が成立しないため、
    send_datagram は黙って無視される。
    """
    client, server = _create_session_pair()
    assert client.connect(0, "https://localhost/webtransport") is True
    headers = _setup_connect(client, server, 0)
    server.receive_stream_data(0, headers, False)

    # サーバーが非 2xx で拒否する
    server.reject_session(0, status_code)
    _pump(server, client)

    # 拒否後の send_datagram は送出されない
    client.send_datagram(0, b"after-reject")
    assert client.get_datagrams_to_send() == []


@pytest.mark.parametrize(
    "status_code",
    [403, 302, 500],
    ids=["forbidden", "redirect", "server_error"],
)
def test_client_non_2xx_response_open_stream_fails(status_code: int) -> None:
    """拒否されたセッション ID 宛の open_stream が失敗することを確認

    拒否後に session_ids_ から削除されるため、open_stream のメンバーシップ
    確認が成立せず false を返す (draft-ietf-webtrans-http3-17 Section 6 の
    MUST)。
    """
    client, server = _create_session_pair()
    assert client.connect(0, "https://localhost/webtransport") is True
    headers = _setup_connect(client, server, 0)
    server.receive_stream_data(0, headers, False)

    # 拒否前の楽観的オープンは成功する (draft-ietf-webtrans-http3-17
    # Section 4 の楽観的オープン。nghttp3 は応答受信前でも wt.session の
    # 存在のみで open を許容する)。スケジューラに残らないよう書き出して
    # から次に進む
    assert client.open_stream(0, 4, False) is True
    client.get_streams_to_send()

    # サーバーが非 2xx で拒否する
    server.reject_session(0, status_code)
    _pump(server, client)

    # 拒否後の open_stream は失敗する
    assert client.open_stream(0, 4, False) is False


@pytest.mark.parametrize(
    "status_code",
    [403, 302, 500],
    ids=["forbidden", "redirect", "server_error"],
)
def test_client_non_2xx_response_no_session_closed_event(status_code: int) -> None:
    """拒否されたセッションに対して SessionClosed イベントが発火しないことを確認

    非 2xx 応答ではセッションは一度も確立されていない
    (draft-ietf-webtrans-http3-17 Section 3.2) ため、SessionClosed
    (セッション終了の通知) の意味論が合わない。黙って削除する。
    本テストは修正前実装でも通る設計ピンであり、SessionClosed 不発火の
    意味論を守る (nghttp3 の abort_stream 由来の RESET_STREAM /
    STOP_SENDING イベントは QUIC 層への通知のため発火する)。
    """
    client, server = _create_session_pair()
    assert client.connect(0, "https://localhost/webtransport") is True
    headers = _setup_connect(client, server, 0)
    server.receive_stream_data(0, headers, False)

    # サーバーが非 2xx で拒否する
    server.reject_session(0, status_code)
    _pump(server, client)

    # SessionClosed は発火しない
    assert all(event.type != h3.EventType.SESSION_CLOSED for event in _drain_events(client))


def test_client_1xx_intermediate_response_keeps_session() -> None:
    """1xx 中間応答ではセッション ID を削除せず最終応答を待つことを確認

    1xx は中間応答であり最終応答ではない (RFC 9110 Section 15.2)。nghttp3 は
    1xx を受信すると status_code を -1 に戻して最終応答を待つ。バインディングは
    1xx を拒否として扱わず、セッション ID を残す。1xx の後に届いた最終応答
    (403) で初めてセッションを拒否する (draft-ietf-webtrans-http3-17
    Section 3.2 の「2xx 応答を受信したときにセッションが確立される」)。
    """
    client, server = _create_session_pair()
    assert client.connect(0, "https://localhost/webtransport") is True
    headers = _setup_connect(client, server, 0)
    server.receive_stream_data(0, headers, False)

    # 103 中間応答の HEADERS フレームを FIN なしで注入する
    client.receive_stream_data(0, _encode_headers_frame(_QPACK_STATUS_103), False)

    # セッション ID は残り、SESSION_REJECTED も SessionClosed も発火しない
    assert client.get_session_ids() == [0]
    events = _drain_events(client)
    assert all(event.type != h3.EventType.SESSION_REJECTED for event in events)
    assert all(event.type != h3.EventType.SESSION_CLOSED for event in events)
    assert client.is_closed() is False

    # 最終応答 (403) を受信するとセッション ID は削除される
    server.reject_session(0, 403)
    _pump(server, client)
    assert client.get_session_ids() == []
    rejected_events = [
        event for event in _drain_events(client) if event.type == h3.EventType.SESSION_REJECTED
    ]
    assert len(rejected_events) == 1
    assert rejected_events[0].status_code == 403


def test_client_1xx_with_fin_is_connection_error() -> None:
    """1xx 中間応答の直後に FIN で終端されたストリームは接続エラーになることを確認

    1xx は中間応答であり最終応答が必須である (RFC 9110 Section 15.2)。
    nghttp3 はフィールドセクションの終端で fin を受け取った場合に HTTP
    メッセージの完全性を検証し (nghttp3 の d4beb5d「Fix end_headers and
    end_trailers called with fin before cl check」)、1xx の後に最終応答を
    欠いたまま終端されると NGHTTP3_ERR_MALFORMED_HTTP_MESSAGING (-107) を
    返す。クライアントは接続エラーとして ERROR イベント (107) を積み closed
    になる。1xx 応答を FIN 付きで送出する reject_session(103) は誤用であり、
    バインディングは 200-599 以外の status_code を ValueError にする。
    """
    client, server = _create_session_pair()
    assert client.connect(0, "https://localhost/webtransport") is True
    headers = _setup_connect(client, server, 0)
    server.receive_stream_data(0, headers, False)

    # 103 中間応答の HEADERS フレームを FIN 付きで注入する
    client.receive_stream_data(0, _encode_headers_frame(_QPACK_STATUS_103), True)

    assert client.is_closed() is True
    events = _drain_events(client)
    error_events = [event for event in events if event.type == h3.EventType.ERROR]
    assert len(error_events) == 1
    assert error_events[0].error_code == 107
    assert error_events[0].error_message == "ERR_MALFORMED_HTTP_MESSAGING"


def test_client_response_201_session_kept_until_fin() -> None:
    """2xx 非 200 応答 (201) のセッションがセッション確立として扱われることを確認

    nghttp3 は 2xx 全般をセッション確立として扱う (status_code / 100 == 2
    による confirm) ため、201 応答は有効なセッションである。session_ids_
    に残ること・SESSION_READY が発火すること (2xx 全般で発火する契約。
    h2 側と同じ) を確認し、FIN 到着後は既存の FIN 経路で後始末
    されることを確認する。
    """
    client, server = _create_session_pair()
    assert client.connect(0, "https://localhost/webtransport") is True
    headers = _setup_connect(client, server, 0)
    server.receive_stream_data(0, headers, False)

    # サーバーが 201 で応答する (reject_session は任意のステータスコードで
    # 応答を生成できる。accept_session は 200 固定のため 2xx 非 200 は
    # こちらで生成する)
    server.reject_session(0, 201)
    for _ in range(64):
        sent = False
        for stream_id, data, fin in server.get_streams_to_send():
            sent = True
            if stream_id == 0:
                # サーバーが送出する FIN フラグを外してヘッダーのみ届ける
                client.receive_stream_data(stream_id, data, False)
            else:
                client.receive_stream_data(stream_id, data, fin)
        if not sent:
            break

    # 2xx のため削除されず、SESSION_READY が発火する (2xx 全般)。
    # セッションは確立済みとして実用可能 (send_datagram / open_stream が
    # 成功する)
    assert client.get_session_ids() == [0]
    ready_events = [
        event for event in _drain_events(client) if event.type == h3.EventType.SESSION_READY
    ]
    assert len(ready_events) == 1
    assert ready_events[0].session_id == 0
    client.send_datagram(0, b"alive")
    assert len(client.get_datagrams_to_send()) == 1
    assert client.open_stream(0, 4, False) is True

    # FIN 到着後は既存の FIN 経路 (end_stream コールバック) で後始末される
    client.receive_stream_data(0, b"", True)
    assert client.get_session_ids() == []
    closed_events = [
        event for event in _drain_events(client) if event.type == h3.EventType.SESSION_CLOSED
    ]
    assert len(closed_events) == 1
    assert closed_events[0].session_id == 0


def test_client_accept_200_normal_session_unaffected() -> None:
    """通常のセッション確立 (200 応答) が非 2xx 応答処理の影響を受けないことを確認

    SESSION_READY の発火条件 (2xx 全般 = 先頭文字が '2') は非 2xx 拒否処理の
    追加後も維持される。通常の確立経路の維持を守る回帰ピン。
    """
    client, server = _create_session_pair()
    session_id = _connect_session(client, server, 0)

    # クライアントで SESSION_READY が発火し、セッションが確立される
    assert client.get_session_ids() == [session_id]


def test_client_non_2xx_rejected_event_includes_status_code() -> None:
    """拒否時の SESSION_REJECTED イベントに status_code が含まれることを確認

    非 2xx 応答 (403) の受信で SESSION_REJECTED イベントが発火し、
    status_code フィールドに応答の HTTP status code がパースされて入る
    (h2 側の SessionRejected と同じ構造)。高レベル Client.connect が
    False を返す根拠になる。
    """
    client, server = _create_session_pair()
    assert client.connect(0, "https://localhost/webtransport") is True
    headers = _setup_connect(client, server, 0)
    server.receive_stream_data(0, headers, False)

    # サーバーが 403 で拒否する
    server.reject_session(0, 403)
    _pump(server, client)

    # セッション ID は削除され、SessionRejected (status_code 403) が発火する
    assert client.get_session_ids() == []
    rejected_events = [
        event for event in _drain_events(client) if event.type == h3.EventType.SESSION_REJECTED
    ]
    assert len(rejected_events) == 1
    assert rejected_events[0].session_id == 0
    assert rejected_events[0].status_code == 403


def test_client_1xx_then_final_response_rejected_event_status_code() -> None:
    """1xx 中間応答の後の最終応答で SESSION_REJECTED の status_code が確定することを確認

    1xx は SESSION_REJECTED を発火させず、最終応答 (403) の status_code が
    SESSION_REJECTED イベントに載る。高レベル Client.connect が False を
    返す根拠になる。
    """
    client, server = _create_session_pair()
    assert client.connect(0, "https://localhost/webtransport") is True
    headers = _setup_connect(client, server, 0)
    server.receive_stream_data(0, headers, False)

    # 103 中間応答の HEADERS フレームを FIN なしで注入する
    client.receive_stream_data(0, _encode_headers_frame(_QPACK_STATUS_103), False)
    # 1xx では SESSION_REJECTED は発火しない
    assert all(event.type != h3.EventType.SESSION_REJECTED for event in _drain_events(client))

    # 最終応答 (403) で SESSION_REJECTED (status_code 403) が発火する
    server.reject_session(0, 403)
    _pump(server, client)

    assert client.get_session_ids() == []
    rejected_events = [
        event for event in _drain_events(client) if event.type == h3.EventType.SESSION_REJECTED
    ]
    assert len(rejected_events) == 1
    assert rejected_events[0].status_code == 403
