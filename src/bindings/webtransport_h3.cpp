/**
 * WebTransport over HTTP/3 バインディング実装
 */

#include "webtransport_h3.h"

#include "header_convert.h"
#include "python_input.h"
#include "text_util.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <string>

namespace webtransport {
namespace h3 {

namespace {

// draft-ietf-webtrans-http3-16 Section 4.4 / Figure 4。
// アプリの 32bit エラーコードを WT_APPLICATION_ERROR レンジへ変換する。
// 予約済みコードポイント (0x1f * N + 0x21) をスキップする。
constexpr uint64_t kWtApplicationErrorFirst = 0x52e4a40fa8dbULL;
constexpr uint64_t kMaxApplicationErrorCode = 0xffffffffULL;

uint64_t webtransport_code_to_http_code(uint64_t n) {
  if (n > kMaxApplicationErrorCode) {
    throw std::invalid_argument("application error code out of uint32 range");
  }
  return kWtApplicationErrorFirst + n + (n / 0x1eULL);
}

// WT_CLOSE_SESSION の Application Error Message の最大長 (draft-17 Section 6
// の「its length MUST NOT exceed 1024 bytes」)
constexpr size_t kMaxApplicationErrorMessageBytes = 1024;

// 受信側の H3_MESSAGE_ERROR リセット (handle_wt_close_session_error) で使う
// H3_MESSAGE_ERROR (nghttp3.h の公開定数)。WT_CLOSE_SESSION の Application
// Error Message の不正 (1024 バイト超・4 バイト未満の不正な長さ・不正 UTF-8)
// 受信時の CONNECT ストリームのリセットに使う (draft-17 Section 6 の MUST)
constexpr uint64_t kH3MessageError = NGHTTP3_H3_MESSAGE_ERROR;

// HTTP/3 フレーム種別 HEADERS (RFC 9114 Section 7.2.2)
constexpr uint64_t kH3FrameTypeHeaders = 0x01;

// HTTP/3 フレーム種別 SETTINGS (RFC 9114 Section 7.2.4)
constexpr uint64_t kH3FrameTypeSettings = 0x04;

// WebTransport の双方向ストリームシグナル値 (draft-ietf-webtrans-http3-17
// Section 4.3)。双方向ストリームの最初のバイト列に限り、フレーム種別として
// 現れてよい
constexpr uint64_t kH3FrameTypeWtStreamBidi = 0x41;

// WT_STREAM の誤配置を通知する H3_FRAME_UNEXPECTED (RFC 9114 Section 8.1)
constexpr uint64_t kH3FrameUnexpected = 0x0105;

// 制御ストリームタイプ (RFC 9114 Section 6.2.1)
constexpr uint64_t kH3StreamTypeControl = 0x00;

// SETTINGS_WT_ENABLED の codepoint。
// draft-16 までは 0x2c7cf000、draft-17 からは 0x20b8933b を使う
// (draft-ietf-webtrans-http3-17 Section 9.2)。両方を送出して
// 旧 draft のピアとの相互運用を維持する (同 Section 7.1)
constexpr uint64_t kWtEnabledDraft16 = 0x2c7cf000ULL;
constexpr uint64_t kWtEnabledDraft17 = 0x20b8933bULL;

// 受信した SETTINGS フレームのペイロード長の上限。制御ストリームはピアが
// 送る任意のバイト列であり、巨大な length を保持し続けないようにする。
// RFC 9114 は SETTINGS の具体的な上限を定めていないため、実装上限として
// 1 MiB を置く。超過時は nghttp3 へそのまま渡す
constexpr uint64_t kMaxObservedSettingsPayload = 1024ULL * 1024ULL;

// HTTP/3 フレームヘッダー (種別 varint + 長さ varint) の解釈を試みる。
// RFC 9000 Section 16 の可変長整数に基づき、先頭バイトの上位 2 ビットで
// varint 長が決まるため、nghttp3_get_uvarintlen で必要バイト数が分かる。
// バッファ不足の場合は false を返し、呼び出し側は蓄積して再試行する。
// パース成功時は種別・ペイロード長・ヘッダー長 (種別 varint 長 + 長さ
// varint 長) を返す。ペイロード長は RFC 9000 Section 16 の上限 (2^62-1)
// のため、ヘッダー長 (最大 16) との加算は 64 bit でオーバーフローしない
bool try_parse_h3_frame_header(const uint8_t* data,
                               size_t length,
                               uint64_t* frame_type,
                               uint64_t* payload_length,
                               size_t* header_length) {
  if (length == 0) {
    return false;
  }
  size_t type_length = nghttp3_get_uvarintlen(data);
  // 長さ varint の先頭 1 バイトが無ければ範囲外読み出しになるため、
  // 不足として扱う
  if (length <= type_length) {
    return false;
  }
  size_t length_length = nghttp3_get_uvarintlen(data + type_length);
  if (length < type_length + length_length) {
    return false;
  }
  uint64_t parsed_type = 0;
  uint64_t parsed_length = 0;
  nghttp3_get_uvarint(&parsed_type, data);
  nghttp3_get_uvarint(&parsed_length, data + type_length);
  *frame_type = parsed_type;
  *payload_length = parsed_length;
  *header_length = type_length + length_length;
  return true;
}

// 制御ストリームの先頭に SETTINGS フレームがある場合、その SETTINGS
// ペイロード内の SETTINGS_WT_ENABLED を from から to へ置き換える。
// codepoint はどちらも 4 バイト varint であり、値も 1 バイトなので、
// フレーム長を変えずに置き換えられる。
//
// 送出側では古い互換用 codepoint を draft-17 の codepoint に、受信側では
// draft-17 の codepoint を nghttp3 が認識する draft-16 の codepoint に
// 読み替えるために使う。
//
// nghttp3 は SETTINGS フレームを 1 回の writev_stream で書き出すため、
// 通常は data にフレーム全体が含まれる。分割されている場合や、対象の
// codepoint が見つからない場合は false を返す
bool try_rewrite_settings_codepoint(std::vector<uint8_t>& data,
                                    uint64_t from,
                                    uint64_t to) {
  if (data.empty()) {
    return false;
  }

  uint64_t stream_type = 0;
  nghttp3_get_uvarint(&stream_type, data.data());
  size_t stream_type_length = nghttp3_get_uvarintlen(data.data());
  if (stream_type != kH3StreamTypeControl ||
      data.size() <= stream_type_length) {
    return false;
  }

  uint64_t frame_type = 0;
  uint64_t payload_length = 0;
  size_t header_length = 0;
  if (!try_parse_h3_frame_header(data.data() + stream_type_length,
                                 data.size() - stream_type_length, &frame_type,
                                 &payload_length, &header_length)) {
    return false;
  }
  if (frame_type != kH3FrameTypeSettings) {
    return false;
  }

  size_t payload_start = stream_type_length + header_length;
  if (payload_length > data.size() - payload_start) {
    // SETTINGS フレームが分割されている。nghttp3 は通常 1 チャンクで
    // 書き出すため、ここに来るのは例外的な経路である
    return false;
  }
  size_t payload_end = payload_start + static_cast<size_t>(payload_length);

  // SETTINGS ペイロードは (ID, 値) の varint の並びである
  // (RFC 9114 Section 7.2.4.1)
  size_t offset = payload_start;
  while (offset < payload_end) {
    size_t id_length = nghttp3_get_uvarintlen(data.data() + offset);
    if (id_length > payload_end - offset) {
      return false;
    }
    uint64_t id = 0;
    nghttp3_get_uvarint(&id, data.data() + offset);

    size_t value_offset = offset + id_length;
    if (value_offset >= payload_end) {
      return false;
    }
    size_t value_length = nghttp3_get_uvarintlen(data.data() + value_offset);
    if (value_length > payload_end - value_offset) {
      return false;
    }

    if (id == from) {
      // 値が 1 の WebTransport 有効化だけを置き換える。0 や 2 以上を
      // 有効化に化けさせない
      uint64_t value = 0;
      nghttp3_get_uvarint(&value, data.data() + value_offset);
      if (value != 1) {
        return false;
      }

      uint8_t encoded[8] = {};
      uint8_t* encoded_end = nghttp3_put_uvarint(encoded, to);
      size_t encoded_length = static_cast<size_t>(encoded_end - encoded);
      if (encoded_length != id_length) {
        return false;
      }
      std::copy(encoded, encoded_end, data.data() + offset);
      return true;
    }

    offset = value_offset + value_length;
  }

  return false;
}

// 制御ストリームの SETTINGS フレームに draft-17 の SETTINGS_WT_ENABLED を
// 追加する。既存の codepoint (draft-02 / draft-07 / draft-14 / draft-15)
// は Chromium / Firefox / WebKit がそれぞれ使うため、置き換えずに残す。
// フレーム長が変わるため、SETTINGS ペイロードと長さ varint を組み直す。
//
// 追加したバイト列は nghttp3 の送信バッファには存在しない。制御ストリーム
// は HTTP/3 のフロー制御対象ではないため、nghttp3 へ通知する書き込み・ACK
// オフセットは元のバッファ長のままでよい (get_streams_to_send を参照)
bool try_add_wt_enabled_draft17(std::vector<uint8_t>& data) {
  if (data.empty()) {
    return false;
  }

  uint64_t stream_type = 0;
  nghttp3_get_uvarint(&stream_type, data.data());
  size_t stream_type_length = nghttp3_get_uvarintlen(data.data());
  if (stream_type != kH3StreamTypeControl ||
      data.size() <= stream_type_length) {
    return false;
  }

  uint64_t frame_type = 0;
  uint64_t payload_length = 0;
  size_t header_length = 0;
  if (!try_parse_h3_frame_header(data.data() + stream_type_length,
                                 data.size() - stream_type_length, &frame_type,
                                 &payload_length, &header_length)) {
    return false;
  }
  if (frame_type != kH3FrameTypeSettings) {
    return false;
  }

  size_t payload_start = stream_type_length + header_length;
  if (payload_length > data.size() - payload_start) {
    // SETTINGS フレームが分割されている。nghttp3 は通常 1 チャンクで
    // 書き出すため、ここに来るのは例外的な経路である
    return false;
  }
  size_t payload_end = payload_start + static_cast<size_t>(payload_length);

  std::vector<std::pair<uint64_t, uint64_t>> entries;
  size_t offset = payload_start;
  while (offset < payload_end) {
    size_t id_length = nghttp3_get_uvarintlen(data.data() + offset);
    if (id_length > payload_end - offset) {
      return false;
    }
    uint64_t id = 0;
    nghttp3_get_uvarint(&id, data.data() + offset);

    size_t value_offset = offset + id_length;
    if (value_offset >= payload_end) {
      return false;
    }
    size_t value_length = nghttp3_get_uvarintlen(data.data() + value_offset);
    if (value_length > payload_end - value_offset) {
      return false;
    }
    uint64_t value = 0;
    nghttp3_get_uvarint(&value, data.data() + value_offset);

    if (id == kWtEnabledDraft17) {
      // 既に draft-17 の codepoint を含む場合は何もしない
      return false;
    }

    entries.emplace_back(id, value);
    offset = value_offset + value_length;
  }

  entries.emplace_back(kWtEnabledDraft17, 1);

  std::vector<uint8_t> payload;
  for (const auto& [id, value] : entries) {
    uint8_t encoded[8] = {};
    uint8_t* encoded_end = nghttp3_put_uvarint(encoded, id);
    payload.insert(payload.end(), encoded, encoded_end);
    encoded_end = nghttp3_put_uvarint(encoded, value);
    payload.insert(payload.end(), encoded, encoded_end);
  }

  std::vector<uint8_t> rebuilt;
  rebuilt.insert(
      rebuilt.end(), data.begin(),
      data.begin() + static_cast<std::ptrdiff_t>(stream_type_length));
  uint8_t encoded[8] = {};
  uint8_t* encoded_end = nghttp3_put_uvarint(encoded, kH3FrameTypeSettings);
  rebuilt.insert(rebuilt.end(), encoded, encoded_end);
  encoded_end = nghttp3_put_uvarint(encoded, payload.size());
  rebuilt.insert(rebuilt.end(), encoded, encoded_end);
  rebuilt.insert(rebuilt.end(), payload.begin(), payload.end());
  // SETTINGS の後に続くフレームがあればそのまま残す
  rebuilt.insert(rebuilt.end(),
                 data.begin() + static_cast<std::ptrdiff_t>(payload_end),
                 data.end());

  data = std::move(rebuilt);
  return true;
}

}  // namespace

// ========== H3Session 実装 ==========

H3Session::H3Session(bool is_server, const H3SessionConfig& config)
    : is_server_(is_server), config_(config) {}

H3Session::~H3Session() {
  if (conn_) {
    nghttp3_conn_del(conn_);
  }
}

std::unique_ptr<H3Session> H3Session::create_client(
    const H3SessionConfig& config) {
  auto session = std::unique_ptr<H3Session>(new H3Session(false, config));
  if (!session->initialize()) {
    return nullptr;
  }
  return session;
}

std::unique_ptr<H3Session> H3Session::create_server(
    const H3SessionConfig& config) {
  auto session = std::unique_ptr<H3Session>(new H3Session(true, config));
  if (!session->initialize()) {
    return nullptr;
  }
  return session;
}

bool H3Session::initialize() {
  // 異常な Config 値で nghttp3 の assert に到達する前に生成失敗にする
  // (RFC 9000 Section 16 の varint 上限 2^62 - 1)
  constexpr uint64_t max_varint = (1ULL << 62) - 1;
  if (config_.max_field_section_size > max_varint ||
      config_.qpack_max_dtable_capacity > max_varint ||
      config_.qpack_blocked_streams > max_varint) {
    return false;
  }
  nghttp3_callbacks callbacks{};
  callbacks.acked_stream_data = acked_stream_data_cb;
  callbacks.stream_close = stream_close_cb;
  callbacks.recv_data = recv_data_cb;
  callbacks.deferred_consume = deferred_consume_cb;
  callbacks.begin_headers = begin_headers_cb;
  callbacks.recv_header = recv_header_cb;
  callbacks.end_headers = end_headers_cb;
  callbacks.end_stream = end_stream_cb;
  callbacks.stop_sending = stop_sending_cb;
  callbacks.reset_stream = reset_stream_cb;
  callbacks.shutdown = shutdown_cb;
  callbacks.recv_settings2 = recv_settings2_cb;
  callbacks.recv_wt_data = recv_wt_data_cb;
  callbacks.recv_wt_close_session = recv_wt_close_session_cb;

  nghttp3_settings settings;
  nghttp3_settings_default(&settings);
  settings.max_field_section_size = config_.max_field_section_size;
  settings.qpack_max_dtable_capacity = config_.qpack_max_dtable_capacity;
  settings.qpack_blocked_streams = config_.qpack_blocked_streams;

  // WebTransport を有効化
  settings.enable_connect_protocol = 1;
  settings.h3_datagram = 1;
  settings.wt_enabled = 1;

  int rv;
  if (is_server_) {
    rv = nghttp3_conn_server_new(&conn_, &callbacks, &settings,
                                 nghttp3_mem_default(), this);
  } else {
    rv = nghttp3_conn_client_new(&conn_, &callbacks, &settings,
                                 nghttp3_mem_default(), this);
  }

  return rv == 0;
}

nghttp3_ssize H3Session::read_from_nghttp3(int64_t stream_id,
                                           const uint8_t* data,
                                           size_t length,
                                           bool fin) {
  // 上限超過で拒否した受理前ストリームへのデータは nghttp3 へ渡さない。
  // nghttp3_conn_close_stream 後の再投入でストリームが再生成されるのを防ぐ。
  // 受け取ったバイト数は消費済みとして返す (高レベル層は戻り値を使用しないが、
  // 既存の戻り値契約に合わせて全量消費とする)。FIN でピアの送信が完了したら
  // 再投入防止の記録を解放する
  if (rejected_pre_accept_stream_ids_.count(stream_id) > 0) {
    if (fin) {
      rejected_pre_accept_stream_ids_.erase(stream_id);
    }
    return static_cast<nghttp3_ssize>(length);
  }

  // タイムスタンプを 0 にして read_stream2 を使用
  // nghttp3 は WebTransport データストリームのヘッダを自動的にパースし、
  // recv_wt_data コールバックを呼び出す
  //
  // サーバー側のクライアント起動双方向ストリーム (%4 == 0) では、CONNECT
  // ストリームの FIN を nghttp3 へ渡さず保留する。nghttp3 は読み取り側が
  // EOF に達した CONNECT ストリームへの nghttp3_conn_submit_wt_response を
  // NGHTTP3_ERR_INVALID_STATE で拒否するため (draft-17 対応の WebTransport
  // 実装)、FIN をそのまま渡すと 2xx を送出できず受理できなくなる。受理前
  // FIN でも 2xx を送出してから終了する意味論 (draft-ietf-webtrans-http3-17
  // Section 6 のセッション終了条件のうち CONNECT ストリームのクローズ) を
  // 保つため、受理確定 (2xx の書き出し完了) 後の close_stream まで FIN を
  // 保留する。
  //
  // CONNECT かどうかはヘッダー処理 (end_headers_cb) の完了後にしか分から
  // ないため、判定できるまでは一律に保留する。CONNECT 以外と判定できた
  // ストリームの FIN は flush_held_fins が即座に nghttp3 へ届ける。
  //
  // フレームヘッダーの解釈に足りないバイトで FIN が届いた場合は、不完全な
  // フレームの終端を nghttp3 に判定させる (H3_FRAME_ERROR)。保留すると
  // エラー検知が失われるため対象外とする
  bool incomplete_frame_prefix = false;
  auto guard_it = headers_guards_.find(stream_id);
  if (guard_it != headers_guards_.end() && !guard_it->second.header_parsed) {
    incomplete_frame_prefix = true;
  }

  bool hold_fin = fin && is_server_ && stream_id % 4 == 0 &&
                  accepted_session_ids_.count(stream_id) == 0 &&
                  stream_info_.count(stream_id) == 0 &&
                  !incomplete_frame_prefix;

  // CONNECT ストリームへ FIN を届ける間は、nghttp3 が CONNECT ストリーム
  // 自身に要求する RESET_STREAM / STOP_SENDING をイベント化しない (理由は
  // processing_ctrl_fin_stream_id_ の宣言コメント)
  bool delivers_ctrl_fin =
      fin && !hold_fin && session_ids_.count(stream_id) > 0;
  if (delivers_ctrl_fin) {
    processing_ctrl_fin_stream_id_ = stream_id;
  }

  nghttp3_ssize consumed = nghttp3_conn_read_stream2(
      conn_, stream_id, data, length, (fin && !hold_fin) ? 1 : 0, 0);

  processing_ctrl_fin_stream_id_ = -1;

  if (consumed < 0) {
    handle_read_error(stream_id, consumed);
    return consumed;
  }

  if (hold_fin) {
    held_server_bidi_fin_stream_ids_.insert(stream_id);
  }

  enforce_pre_accept_buffer_limit(stream_id, length,
                                  static_cast<size_t>(consumed), fin);
  return consumed;
}

void H3Session::handle_read_error(int64_t stream_id, nghttp3_ssize consumed) {
  // WT_CLOSE_SESSION 関連のストリームエラー検知時の分離処理:
  // - NGHTTP3_ERR_WT_MESSAGE_ERROR (以前の nghttp3 は
  //   NGHTTP3_ERR_H3_MESSAGE_ERROR を返していた) かつ CONNECT ストリームは、
  //   WT_CLOSE_SESSION の Application Error Message が 1024 バイト超
  //   (または 4 バイト未満の不正な長さ) の経路 (draft-17 Section 6 の MUST:
  //   H3_MESSAGE_ERROR でのストリームリセット)。コールバックは発火していないため
  //   session_ids_ に残存しており、リセット処理はここで行う。ストリーム
  //   エラーであり接続エラーではないため Error イベントは積まない
  // - recv_wt_close_session_cb で検知した不正 UTF-8 は保留され、コールバック
  //   の非 0 戻りが NGHTTP3_ERR_CALLBACK_FAILURE として返る。リセット処理は
  //   保留したセッション ID で行い、接続エラーの通知 (Error イベント) は
  //   汎用の負値分岐と同じ挙動で積む (ストリームエラーが接続エラー風に
  //   通知されるが、高レベル層は接続クローズに直接作用しないため許容)
  bool wt_close_session_error = false;
  if ((consumed == NGHTTP3_ERR_H3_MESSAGE_ERROR ||
       consumed == NGHTTP3_ERR_WT_MESSAGE_ERROR) &&
      session_ids_.count(stream_id) > 0) {
    handle_wt_close_session_error(stream_id);
    wt_close_session_error = true;
  }
  if (pending_wt_close_session_error_session_id_.has_value()) {
    int64_t pending_session_id = *pending_wt_close_session_error_session_id_;
    pending_wt_close_session_error_session_id_.reset();
    handle_wt_close_session_error(pending_session_id);
    wt_close_session_error = true;
  }
  if (!wt_close_session_error) {
    H3Event event;
    event.type = H3EventType::Error;
    event.stream_id = stream_id;
    event.error_code = static_cast<uint64_t>(-consumed);
    event.error_message = nghttp3_strerror(static_cast<int>(consumed));
    push_event(std::move(event));
  }
  // nghttp3 の負値 return は「接続エラーであり、接続を閉じなければ
  // ならない」(nghttp3.h の nghttp3_conn_read_stream2 の docstring)。
  // 接続エラーは HTTP/3 のフレームレイヤエラー (H3_FRAME_ERROR 等) と
  // ライブラリ内部エラー (NOMEM 等) の両方を含むため、負値のうち
  // ストリームレベルのエラー (WT_CLOSE_SESSION の不正メッセージの
  // リセット処理。NGHTTP3_ERR_H3_MESSAGE_ERROR /
  // NGHTTP3_ERR_WT_MESSAGE_ERROR と不正 UTF-8 検知由来の CALLBACK_FAILURE
  // を含む) だけを除外し、それ以外は closed_ = true を
  // 立てる (http3.cpp の Http3Connection / http2.cpp の
  // Http2Connection の負値時 closed_ と対称)。draft-17 Section 6 の
  // MUST はストリームのリセットのみを要求し、接続を継続すべきため
  // ストリームエラーは除外する)
  if (!wt_close_session_error) {
    closed_ = true;
  }
}

bool H3Session::observe_bidi_stream_frame(int64_t stream_id,
                                          const std::vector<uint8_t>& data) {
  // 双方向ストリームだけを対象にする (クライアント %4==0 / サーバー %4==1)
  if (stream_id % 4 != 0 && stream_id % 4 != 1) {
    return false;
  }

  BidiFrameObserver& observer = bidi_frame_observers_[stream_id];
  if (observer.stopped) {
    return false;
  }

  size_t offset = 0;
  while (offset < data.size()) {
    if (observer.position < observer.next_frame_offset) {
      // フレームペイロードの途中。次のフレーム境界まで読み飛ばす
      uint64_t remaining = observer.next_frame_offset - observer.position;
      uint64_t available = data.size() - offset;
      uint64_t skip = std::min(remaining, available);
      observer.position += skip;
      offset += static_cast<size_t>(skip);
      continue;
    }

    // フレーム境界。ヘッダーを 1 バイトずつ蓄積し、種別と長さが揃ったら
    // 解釈する。最大 16 バイトで足りる (種別・長さとも最大 8 バイト varint)
    observer.header.push_back(data[offset]);
    ++offset;
    ++observer.position;

    uint64_t frame_type = 0;
    uint64_t payload_length = 0;
    size_t header_length = 0;
    if (!try_parse_h3_frame_header(observer.header.data(),
                                   observer.header.size(), &frame_type,
                                   &payload_length, &header_length)) {
      if (observer.header.size() >= 16) {
        // 不正なフレームヘッダーは nghttp3 に判定させる
        observer.stopped = true;
        return false;
      }
      continue;
    }

    if (frame_type == kH3FrameTypeWtStreamBidi) {
      if (observer.next_frame_offset == 0) {
        // 最初のフレームが WT_STREAM なら正しい。以降のバイト列は
        // アプリデータであり、フレームとして解釈してはならない
        observer.stopped = true;
        observer.header.clear();
        return false;
      }
      observer.misplaced = true;
      observer.stopped = true;
      return true;
    }

    // 通常の HTTP/3 フレーム。次のフレーム境界までペイロードを読み飛ばす
    observer.next_frame_offset = observer.position + payload_length;
    observer.header.clear();
  }

  return false;
}

bool H3Session::is_remote_uni_stream_id(int64_t stream_id) const {
  // QUIC のストリーム ID は下位 2 ビットで起点と方向が決まる
  // (RFC 9000 Section 2.1)。サーバーから見たクライアント起点の単方向は
  // %4==2、クライアントから見たサーバー起点の単方向は %4==3 である
  if (is_server_) {
    return stream_id % 4 == 2;
  }
  return stream_id % 4 == 3;
}

bool H3Session::handle_peer_uni_stream_data(int64_t stream_id,
                                            const std::vector<uint8_t>& data,
                                            bool fin,
                                            std::vector<uint8_t>* forwarded,
                                            bool* forwarded_fin) {
  if (!is_remote_uni_stream_id(stream_id)) {
    return false;
  }

  if (stream_id == peer_control_stream_id_) {
    // SETTINGS フレームを nghttp3 へ渡した後の制御ストリームは
    // そのまま通常経路で流す
    if (peer_control_forwarded_) {
      return false;
    }
    peer_control_buffer_.insert(peer_control_buffer_.end(), data.begin(),
                                data.end());
  } else {
    // 分類済みの非制御ストリーム (QPACK / WT 単方向) は通常経路で流す
    if (classified_peer_uni_stream_ids_.count(stream_id) > 0) {
      return false;
    }
    classified_peer_uni_stream_ids_.insert(stream_id);

    if (data.empty() || data[0] != static_cast<uint8_t>(kH3StreamTypeControl)) {
      return false;
    }
    peer_control_stream_id_ = stream_id;
    peer_control_buffer_ = data;
  }

  if (parse_peer_control_settings()) {
    // nghttp3 に WebTransport 対応を認識させるため、draft-17 の
    // codepoint を draft-16 の codepoint に読み替える
    rewrite_peer_settings_codepoint();
    *forwarded = std::move(peer_control_buffer_);
    *forwarded_fin = fin;
    peer_control_buffer_.clear();
    peer_control_forwarded_ = true;
    return true;
  }

  if (fin) {
    // SETTINGS が揃う前に FIN した場合は、そのまま nghttp3 へ渡して
    // 接続エラーとして処理させる
    *forwarded = std::move(peer_control_buffer_);
    *forwarded_fin = true;
    peer_control_buffer_.clear();
    peer_control_forwarded_ = true;
    return true;
  }

  // SETTINGS フレームの到着待ち。データはバッファに保持する
  return true;
}

bool H3Session::parse_peer_control_settings() {
  if (peer_settings_observed_) {
    return true;
  }
  if (peer_control_buffer_.empty()) {
    return false;
  }

  // 制御ストリームタイプ (0x00) を読み飛ばす
  uint64_t stream_type = 0;
  nghttp3_get_uvarint(&stream_type, peer_control_buffer_.data());
  size_t stream_type_length =
      nghttp3_get_uvarintlen(peer_control_buffer_.data());
  if (stream_type != kH3StreamTypeControl) {
    peer_settings_observed_ = true;
    return true;
  }
  if (peer_control_buffer_.size() <= stream_type_length) {
    return false;
  }

  // SETTINGS フレームのヘッダー (種別 + 長さ)
  uint64_t frame_type = 0;
  uint64_t payload_length = 0;
  size_t header_length = 0;
  if (!try_parse_h3_frame_header(
          peer_control_buffer_.data() + stream_type_length,
          peer_control_buffer_.size() - stream_type_length, &frame_type,
          &payload_length, &header_length)) {
    return false;
  }
  if (frame_type != kH3FrameTypeSettings) {
    // 制御ストリームの先頭が SETTINGS でない場合は nghttp3 が接続エラーに
    // するため、これ以上の観測は不要である
    peer_settings_observed_ = true;
    return true;
  }

  size_t payload_start = stream_type_length + header_length;
  if (payload_length > kMaxObservedSettingsPayload) {
    // 巨大な SETTINGS は観測せずに nghttp3 へ渡す
    peer_settings_observed_ = true;
    return true;
  }
  if (payload_length > peer_control_buffer_.size() - payload_start) {
    // フレーム全体の到着を待つ
    return false;
  }

  // フレーム全体が揃った。ペイロードの解釈と codepoint の読み替えは
  // rewrite_peer_settings_codepoint が行う
  peer_settings_observed_ = true;
  return true;
}

void H3Session::rewrite_peer_settings_codepoint() {
  if (peer_control_buffer_.empty()) {
    return;
  }
  (void)try_rewrite_settings_codepoint(peer_control_buffer_, kWtEnabledDraft17,
                                       kWtEnabledDraft16);
}

void H3Session::enforce_pre_accept_buffer_limit(int64_t stream_id,
                                                size_t length,
                                                size_t consumed,
                                                bool fin) {
  if (!conn_ || consumed > length) {
    return;
  }

  // WebTransport データストリーム以外 (CONNECT・制御・QPACK 等) は -1。
  // これらを計数・拒否の対象にしない
  int64_t session_id = nghttp3_conn_get_stream_wt_session_id(conn_, stream_id);
  if (session_id < 0) {
    return;
  }

  // 受理確定済み (accepted_session_ids_) のセッションは計数しない (受理確定時に
  // nghttp3 のバッファも解除される)
  if (accepted_session_ids_.count(session_id) > 0) {
    return;
  }

  // nghttp3 が今回内部バッファへ取り込んだバイト数。認識用バイト
  // (ストリームタイプ・session ID varint) は consumed に含まれるため
  // 計数対象外になる
  size_t buffered = length - consumed;
  if (buffered == 0) {
    return;
  }

  uint64_t& total = pre_accept_buffered_bytes_[stream_id];
  total += static_cast<uint64_t>(buffered);
  pre_accept_stream_session_ids_[stream_id] = session_id;
  if (total <= config_.wt_pre_accept_buffer_limit) {
    return;
  }

  // 上限超過: 計数を破棄し、以後のデータを受理しないよう記録する。FIN を
  // 伴う場合はピアの送信が完了しているため記録しない。記録は FIN
  // (receive_stream_data / read_from_nghttp3) で解放する。ピアの
  // RESET_STREAM では解放しない: close_stream はアプリ起点のリセットからも
  // 呼ばれ、その場合はピアが送信を続け得るため、解放すると nghttp3 の
  // ストリーム再生成を招く。記録の大きさは、高レベル層が
  // extend_max_streams_bidi / extend_max_streams_uni を呼ばなければ広告済みの
  // 初期同時ストリーム数で有界になる。headers_guards_ に保持中のデータは
  // read_from_nghttp3 の先頭で、以後の受信は receive_stream_data の先頭で
  // 破棄される
  forget_pre_accept_stream(stream_id);
  if (!fin) {
    rejected_pre_accept_stream_ids_.insert(stream_id);
  }

  // 高レベル層に QUIC STOP_SENDING の送出を要求する (draft-ietf-webtrans-http3-16
  // Section 4.6: 上限を超えたストリームは RESET_STREAM または STOP_SENDING を
  // WT_BUFFERED_STREAM_REJECTED で送って閉じる)
  H3Event event;
  event.type = H3EventType::StopSending;
  event.stream_id = stream_id;
  event.session_id = session_id;
  event.error_code = NGHTTP3_WT_BUFFERED_STREAM_REJECTED;
  push_event(std::move(event));

  // nghttp3 内部の受理前バッファを解放する。read_stream2 から戻った後
  // (コールバック外) のため再入にはならない
  (void)nghttp3_conn_close_stream(conn_, stream_id,
                                  NGHTTP3_WT_BUFFERED_STREAM_REJECTED);
}

void H3Session::forget_pre_accept_stream(int64_t stream_id) {
  pre_accept_buffered_bytes_.erase(stream_id);
  pre_accept_stream_session_ids_.erase(stream_id);
}

void H3Session::forget_pre_accept_session(int64_t session_id) {
  for (auto it = pre_accept_stream_session_ids_.begin();
       it != pre_accept_stream_session_ids_.end();) {
    if (it->second == session_id) {
      pre_accept_buffered_bytes_.erase(it->first);
      it = pre_accept_stream_session_ids_.erase(it);
    } else {
      ++it;
    }
  }
}

void H3Session::process_pending_wt_message_error_sessions() {
  if (pending_wt_message_error_session_ids_.empty()) {
    return;
  }
  std::set<int64_t> pending = std::move(pending_wt_message_error_session_ids_);
  pending_wt_message_error_session_ids_.clear();
  for (int64_t session_id : pending) {
    if (session_ids_.count(session_id) == 0) {
      // 既に終了済みのセッション (WT_CLOSE_SESSION の正常終了など) は
      // 後始末済みのため何もしない
      continue;
    }
    // nghttp3 は CONNECT ストリームを H3_MESSAGE_ERROR で abort し、WT セッション
    // を CLOSED にしてデータストリームを WT_SESSION_GONE で abort 済みである
    // (RESET_STREAM / STOP_SENDING イベントは nghttp3 のコールバックが積む)。
    // nghttp3_conn_close_stream を呼ぶと conn_unlink_wt_session が同じデータ
    // ストリームをもう一度 abort してイベントが重複するため、CONNECT ストリーム
    // の削除は行わず、バインディング側の状態だけを後始末する。
    // 受理時に submit した 2xx が未送信のまま残る場合があるため、書き込みを
    // 停止して送出しないようにする (nghttp3 は送信キューからは消さないが、
    // シャットダウン後はスケジュールされない)
    if (conn_ != nullptr && !closed_) {
      nghttp3_conn_shutdown_stream_write(conn_, session_id);
    }
    erase_session_streams(session_id);
    pending_headers_.erase(session_id);
    headers_guards_.erase(session_id);
    bidi_frame_observers_.erase(session_id);
    pending_qpack_blocked_fin_stream_ids_.erase(session_id);
    pending_fin_session_ids_.erase(session_id);
    pending_pre_accept_fin_session_ids_.erase(session_id);
    pre_accept_fin_accepted_session_ids_.erase(session_id);
    pending_stale_2xx_discard_session_ids_.erase(session_id);
    stream_buffers_.erase(session_id);
    shutdown_stream_ids_.erase(session_id);
    held_server_bidi_fin_stream_ids_.erase(session_id);
    session_ids_.erase(session_id);
    accepted_session_ids_.erase(session_id);
    forget_pre_accept_session(session_id);

    // セッション終了を通知する (error_message は空)。draft-17 Section 6 の
    // MUST (不正な Application Error Message は H3_MESSAGE_ERROR でリセット)
    H3Event event;
    event.type = H3EventType::SessionClosed;
    event.session_id = session_id;
    event.error_code = kH3MessageError;
    push_event(std::move(event));
  }
}

void H3Session::process_after_read(int64_t stream_id, bool fin) {
  // 受理前 FIN の検知 (サーバー側の CONNECT ストリームに限定)。
  // 受理前 FIN (サーバーが応答を送信する前に CONNECT ストリームが FIN で
  // 閉じられた) は、nghttp3 が読み取り側の EOF 済み CONNECT ストリームへの
  // 2xx 応答送出を拒否するため、nghttp3 へ渡さずバインディング側で保留する
  // (read_from_nghttp3 の実装コメント参照)。保留するため end_stream
  // コールバックは発火せず、既存の FIN 経路 (end_stream コールバックによる
  // 検知) では検知できない。ここでは receive_stream_data に渡る fin 引数で
  // 直接検知する。
  // end_stream が発火した受理後 FIN は pending_fin_session_ids_ に記録済み
  // のため対象外とし、二重処理を回避する (判定は pending_fin_session_ids_
  // の clear より前に行う)。判定を read_stream2 の後に置くことで、同一
  // 読み取り (ヘッダー + FIN) でも end_headers_cb による session_ids_ への
  // 挿入完了後に検知できる。
  if (fin && is_server_ && session_ids_.count(stream_id) > 0 &&
      pending_fin_session_ids_.count(stream_id) == 0) {
    pending_pre_accept_fin_session_ids_.insert(stream_id);
  }

  // QPACK デコードブロック中の受理前 FIN の検知 (サーバー側の CONNECT
  // ストリームに限定)。上記の検知はヘッダー処理完了 (= end_headers_cb
  // 実行済み) に依存し、ヘッダーが QPACK デコードブロック中に fin 付き
  // データが届くとヘッダー未処理のため検知が成立しない。
  //
  // ブロック中の nghttp3 の挙動: ブロック中のデータは inq にバッファされ、
  // ブロック解除後の再処理 (process_blocked_stream_data) で inq の最後の
  // チャンクに READ_EOF が fin として伝播される (フィールドセクションのみ
  // がバッファされる場合)。しかし read_bidi がヘッダー完了後に「Server has
  // not submitted response」の分岐で WT_SESSION_BLOCKED を立てて早期
  // return するため、almost_done の fin 処理 (end_stream コールバック) に
  // 到達せず fin は喪失する。フィールドセクションに後続データ (DATA
  // フレーム等) が混在する読み取りは、フレーム境界ガードが HEADERS 境界で
  // 分割して保持するため inq に混入しない (ガードなしでは異常挙動する)。
  //
  // なお受理前 FIN は nghttp3 へ渡さず保留するため (read_from_nghttp3)、
  // ブロック中に届いた fin も保留集合側で記録される。以下の移行処理は
  // 保留 FIN の CONNECT 判定 (session_ids_ への挿入確認) を担う。
  //
  // ここでは fin 引数で「fin が渡ったが session_ids_ に未挿入 (ヘッダー未
  // 処理) かつ pending_headers_ に含まれる (begin_headers_cb 発火済み・
  // end_headers_cb 未発火) ストリーム」を保留集合に一時記録し、ブロック
  // 解除後の読み取りで CONNECT 判定 (session_ids_ への挿入) を確認して
  // pending_pre_accept_fin_session_ids_ へ移行する (下記の移行処理)。
  // 記録条件は上記の検知条件 (count > 0) と排他 (count == 0) であり、
  // QPACK ブロックなしの同一読み取り (ヘッダー + FIN) は上記で検知される
  // ため二重検知しない。pending_headers_ のメンバーシップで CONNECT 以外の
  // ストリーム (WT データストリーム・ヘッダー処理済みの通常リクエスト・
  // 制御ストリーム等) の FIN を記録から除外する。セッション確定に至らな
  // かったストリームの記録は end_headers_cb で、ブロック中にリセットされた
  // ストリームの記録は close_stream で除去する (どちらも除去できない場合
  // は接続終了まで残留する既知の制約)。クライアント側 (is_server_ ==
  // false) は受理前 FIN の概念がないため対象外
  if (fin && is_server_ && session_ids_.count(stream_id) == 0 &&
      pending_headers_.count(stream_id) > 0) {
    pending_qpack_blocked_fin_stream_ids_.insert(stream_id);
  }

  // QPACK ブロック解除後に CONNECT 判定された保留ストリームを
  // pending_pre_accept_fin_session_ids_ へ移行する。移行は
  // nghttp3_conn_read_stream2 から戻った後 (end_headers_cb による
  // session_ids_ 挿入・pending_headers_ 削除の後) に行うため、アプリが
  // SESSION_READY を受けて accept_session を呼ぶ時点では既に移行済みで、
  // accept_session 内の既存の移行処理 (pending_pre_accept_fin_session_ids_
  // のメンバーシップ確認) がそのまま機能する。session_ids_ に含まれない
  // 保留ストリーム (まだブロック中・CONNECT 判定されなかった) はそのまま
  // 残す
  for (auto it = pending_qpack_blocked_fin_stream_ids_.begin();
       it != pending_qpack_blocked_fin_stream_ids_.end();) {
    if (session_ids_.count(*it) > 0) {
      pending_pre_accept_fin_session_ids_.insert(*it);
      it = pending_qpack_blocked_fin_stream_ids_.erase(it);
    } else {
      ++it;
    }
  }

  // nghttp3 が不正な WT_CLOSE_SESSION カプセルを検知して CONNECT ストリームを
  // H3_MESSAGE_ERROR で abort したセッションを後始末する (reset_stream_cb が
  // 記録済み)。後続の FIN 経路の close_stream と二重にならないよう、先に
  // 処理する
  process_pending_wt_message_error_sessions();

  // end_stream コールバックで検知した CONNECT ストリームの FIN を処理する。
  // コールバック内で nghttp3 を再度呼ぶと再入になるため、検知したセッション
  // ID は保留集合への記録だけに留め、nghttp3_conn_read_stream2 から戻った
  // この時点で close_stream によりセッション終了の後始末を行う (詳細は
  // end_stream_cb のコメント参照)。read_stream2 がエラーを返した場合も
  // 保留集合をそのまま処理する (エラー由来の Error イベントと SessionClosed
  // が並ぶ可能性は許容する)。close_stream の nghttp3_conn_close_stream
  // 呼び出しは nghttp3 内部でセッションに属するデータストリームを
  // WT_SESSION_GONE で破棄するため、draft-ietf-webtrans-http3-16 Section 6
  // の MUST (セッション終了時に属するストリームを WT_SESSION_GONE でリセット
  // し、新しいデータグラム・ストリームを開かない) が満たされる
  for (int64_t session_id : pending_fin_session_ids_) {
    // FIN 経路の error_code は 0 とする (WT_CLOSE_SESSION 無しの
    // クリーンクローズは error code 0 かつ空のエラー文字列の
    // WT_CLOSE_SESSION と等価。draft-ietf-webtrans-http3-16 Section 6)
    close_stream(session_id, 0);
  }
  pending_fin_session_ids_.clear();

  // 遅延クローズ保留中に WT_CLOSE_SESSION を受信したセッションの未送信
  // 2xx を破棄する。close_stream は read_stream2 から戻ったこの時点で
  // 実行する (コールバック内での再入防止。read_stream2 がエラーを返した
  // 場合も保留集合をそのまま処理する)。詳細は discard_stale_2xx の実装
  // コメント。accept_session が confirm から戻った直後に同処理を実行済み
  // の場合は保留集合が空のため何もしない (二重 close_stream は発生しない)
  discard_stale_2xx();

  // ヘッダー処理が完了し、CONNECT 以外と判定できたストリームの保留 FIN を
  // nghttp3 へ届ける (CONNECT ストリームの FIN は受理確定後の close_stream
  // まで保留する)
  flush_held_fins();
}

void H3Session::flush_held_fins() {
  if (!conn_ || closed_) {
    return;
  }

  // 対象 ID を先に確定する。投入中の close_stream で集合から消える可能性が
  // あるため、投入ごとに再検索する
  std::vector<int64_t> targets;
  targets.reserve(held_server_bidi_fin_stream_ids_.size());
  for (int64_t stream_id : held_server_bidi_fin_stream_ids_) {
    // CONNECT ストリーム (受理前・受理確定後を問わない) は、2xx の書き出し
    // 完了後に close_stream で終了させるまで FIN を保留する
    if (session_ids_.count(stream_id) > 0) {
      continue;
    }
    // ヘッダーが nghttp3 へ未投入の間は CONNECT かどうかを判定できない
    // (QPACK デコードブロック中の保持、フレームヘッダー分割到着、
    // end_headers_cb 未発火を含む)
    auto guard_it = headers_guards_.find(stream_id);
    if (guard_it != headers_guards_.end()) {
      const HeadersFrameGuard& guard = guard_it->second;
      if (!guard.header_parsed) {
        continue;
      }
      if (guard.is_headers &&
          guard.headers_forwarded <
              static_cast<size_t>(guard.headers_total_len)) {
        continue;
      }
    }
    if (pending_headers_.count(stream_id) > 0) {
      continue;
    }
    targets.push_back(stream_id);
  }

  for (int64_t stream_id : targets) {
    if (!conn_ || closed_) {
      return;
    }
    if (held_server_bidi_fin_stream_ids_.erase(stream_id) == 0) {
      continue;
    }
    // CONNECT ストリームではない (WT データストリーム・通常のリクエスト等)
    // ため、保留していた FIN を空読み取りで届ける
    nghttp3_ssize fin_rv =
        nghttp3_conn_read_stream2(conn_, stream_id, nullptr, 0, 1, 0);
    if (fin_rv < 0) {
      handle_read_error(stream_id, fin_rv);
      return;
    }
  }
}

void H3Session::flush_unblocked_held_data() {
  // 二段階走査で投入する。先に対象 ID 群を確定し、投入ごとに再検索・再検証
  // するため、投入中の close_stream による erase と競合しない
  std::vector<int64_t> targets;
  targets.reserve(headers_guards_.size());
  for (const auto& pair : headers_guards_) {
    const int64_t guarded_stream_id = pair.first;
    const HeadersFrameGuard& guard = pair.second;
    if (!guard.header_parsed || !guard.is_headers) {
      continue;
    }
    if (guard.held_data.empty()) {
      continue;
    }
    if (guard.headers_forwarded !=
        static_cast<size_t>(guard.headers_total_len)) {
      continue;
    }
    if (pending_headers_.count(guarded_stream_id) > 0) {
      continue;
    }
    targets.push_back(guarded_stream_id);
  }
  for (int64_t target_stream_id : targets) {
    if (closed_ || conn_ == nullptr) {
      break;
    }
    auto it = headers_guards_.find(target_stream_id);
    if (it == headers_guards_.end()) {
      continue;
    }
    if (it->second.held_data.empty()) {
      continue;
    }
    if (pending_headers_.count(target_stream_id) > 0) {
      continue;
    }
    // close_stream によるガード除去に備え、投入前に保持を取り出す。
    // move 後の vector は空になるため clear は不要である
    std::vector<uint8_t> held = std::move(it->second.held_data);
    bool held_fin = it->second.held_fin;
    it->second.held_fin = false;
    (void)read_from_nghttp3(target_stream_id, held.data(), held.size(),
                            held_fin);
    process_after_read(target_stream_id, held_fin);
  }
}

size_t H3Session::receive_stream_data(int64_t stream_id,
                                      const std::vector<uint8_t>& data,
                                      bool fin) {
  // 負値や varint 上限超えは nghttp3 の assert に到達するため ValueError で
  // 拒否する (RFC 9000 Section 16 の varint 上限 2^62 - 1)
  constexpr int64_t max_varint = (1LL << 62) - 1;
  if (stream_id < 0 || stream_id > max_varint) {
    throw std::invalid_argument("stream_id out of range");
  }
  if (!conn_ || closed_) {
    return 0;
  }

  // バインド済みの自起点単方向ストリーム (制御・QPACK) への受信は
  // nghttp3 の assert に到達するため黙って無視する。自単方向ストリームは
  // 送信専用であり、ピアが正規に応答を返すことはない
  if (stream_id == control_stream_id_ ||
      stream_id == qpack_encoder_stream_id_ ||
      stream_id == qpack_decoder_stream_id_) {
    return 0;
  }

  // 上限超過で拒否した受理前ストリームの後続データは破棄する。nghttp3 へ
  // 渡さず、受け取ったバイト数は消費済みとして返す。FIN でピアの送信が
  // 完了したら再投入防止の記録を解放する
  if (rejected_pre_accept_stream_ids_.count(stream_id) > 0) {
    if (fin) {
      rejected_pre_accept_stream_ids_.erase(stream_id);
    }
    return data.size();
  }

  // 双方向ストリームの最初のフレーム以外に WT_STREAM (0x41) が現れたら
  // 接続エラー H3_FRAME_UNEXPECTED にする (draft-17 Section 4.3 の MUST)。
  // nghttp3 は WebTransport 有効時の新規双方向ストリームに MAYBE_WT_DATA を
  // 立てるため、HEADERS の後の WT_STREAM を受理してしまう。nghttp3 へ渡す
  // 前にバインディング側で拒否する
  if ((stream_id % 4 == 0 || stream_id % 4 == 1) &&
      observe_bidi_stream_frame(stream_id, data)) {
    H3Event event;
    event.type = H3EventType::Error;
    event.stream_id = stream_id;
    event.error_code = kH3FrameUnexpected;
    event.error_message = "WT_STREAM frame in invalid position";
    push_event(std::move(event));
    closed_ = true;
    return 0;
  }

  // 対向の制御ストリームの SETTINGS を draft-17 の codepoint ごと
  // nghttp3 へ渡せる形に読み替える。SETTINGS フレームが揃うまでは
  // バッファに保持し、呼び出し側には消費済みとして返す
  if (is_remote_uni_stream_id(stream_id)) {
    std::vector<uint8_t> forwarded;
    bool forwarded_fin = false;
    if (handle_peer_uni_stream_data(stream_id, data, fin, &forwarded,
                                    &forwarded_fin)) {
      if (!forwarded.empty() || forwarded_fin) {
        nghttp3_ssize consumed = read_from_nghttp3(
            stream_id, forwarded.data(), forwarded.size(), forwarded_fin);
        process_after_read(stream_id, forwarded_fin);
        flush_unblocked_held_data();
        if (consumed < 0) {
          return 0;
        }
      }
      return data.size();
    }
  }

  // フレーム境界ガードの対象外判定。対象外は既存どおり一括で nghttp3 へ渡す
  // - 空データ (空 FIN を含む。FIN 単体の保持は既存の fin 引数検知が担い、
  //   DATA を伴わないため inq 混入が起きない)
  // - クライアント起点双方向 (%4==0) 以外のストリーム。CONNECT は常に
  //   クライアント起点双方向であり、サーバー起点双方向 (%4==1) の受信は
  //   パリティ違反として nghttp3 が接続エラーを返す経路のため、ガードで
  //   吸収せず既存のエラー検知に委ねる。未バインド・ピア起点の単方向
  //   (制御・QPACK・WT 単方向) もここに含まれる (バインド済みの自単方向
  //   と不正な負値・上限超えの ID は関数先頭で処理済みのためここには
  //   到達しない)
  // - 確立済み WT データストリーム (stream_info_ 登録済み。CONNECT ではない)
  //   (バインド済みの自単方向ストリームは関数先頭で無視するためここには
  //   到達しない)
  bool bypass_guard = false;
  if (data.empty()) {
    bypass_guard = true;
  } else if (stream_id % 4 != 0) {
    bypass_guard = true;
  } else if (stream_info_.count(stream_id) > 0) {
    bypass_guard = true;
  }

  if (bypass_guard) {
    nghttp3_ssize consumed =
        read_from_nghttp3(stream_id, data.data(), data.size(), fin);
    process_after_read(stream_id, fin);
    flush_unblocked_held_data();
    if (consumed < 0) {
      return 0;
    }
    return static_cast<size_t>(consumed);
  }

  // 新規の双方向ストリームの先頭フレーム境界を解釈し、HEADERS フレーム全体
  // だけを nghttp3 へ渡して後続バイトを保持する。nghttp3 は QPACK デコード
  // ブロック検知時にフィールドセクション以降のバイトを自前の inq へ取り込
  // み、ブロック解除時の再処理でヒープ破壊を起こすため、「ブロック確定後に
  // 届いたチャンクを保留する」だけでは同一読み取り内の混在を防げない
  HeadersFrameGuard& guard = headers_guards_[stream_id];
  const uint8_t* forward_ptr = nullptr;
  size_t forward_length = 0;
  bool forward_fin = false;
  // nghttp3 へ渡さず保持に回したか (全量保持の場合を含む)
  bool fully_held = false;
  // 結合バッファ (フレームヘッダー分割時のみ使用。常用経路では複写しない)
  std::vector<uint8_t> combined_buffer;

  if (!guard.header_parsed) {
    // 先頭フレーム未解釈の経路。解釈完了までは転送済みバイトが無いため、
    // parse_prefix と今回データを合わせた先頭でフレームヘッダーを解釈する
    if (guard.parse_prefix.empty()) {
      uint64_t frame_type = 0;
      uint64_t payload_length = 0;
      size_t header_length = 0;
      bool parsed =
          try_parse_h3_frame_header(data.data(), data.size(), &frame_type,
                                    &payload_length, &header_length);
      if (!parsed) {
        // フレームヘッダー分割到着の前半。部分転送すると次回読み取りの
        // 先頭解釈がずれるため転送せず蓄積して待つ。FIN 付きの不完全到着は
        // プロトコルエラーとして nghttp3 に判定させる。ガードは残す
        // (参照のダングリング防止と、FIN 後の到着なしのため実害なし)
        if (fin) {
          forward_ptr = data.data();
          forward_length = data.size();
          forward_fin = true;
          guard.parse_prefix.clear();
        } else {
          guard.parse_prefix.assign(data.begin(), data.end());
          guard.held_fin = false;
          // fin なしの部分到着は fin 検知の対象外のため後段処理は不要だが、
          // 移行・保留 FIN 後始末の整合のため process_after_read は行う
          process_after_read(stream_id, false);
          return data.size();
        }
      } else if (frame_type != kH3FrameTypeHeaders) {
        // 先頭が HEADERS でないストリーム (WT データストリーム等) は現行
        // どおり一括で渡す。以後はガード対象外として素通しする
        guard.header_parsed = true;
        guard.is_headers = false;
        guard.parse_prefix.clear();
        forward_ptr = data.data();
        forward_length = data.size();
        forward_fin = fin;
      } else {
        uint64_t total_length = header_length + payload_length;
        guard.header_parsed = true;
        guard.is_headers = true;
        guard.headers_total_len = total_length;
        guard.parse_prefix.clear();
        if (static_cast<uint64_t>(data.size()) <= total_length) {
          forward_ptr = data.data();
          forward_length = data.size();
          forward_fin = fin;
          guard.headers_forwarded = data.size();
        } else {
          forward_ptr = data.data();
          forward_length = static_cast<size_t>(total_length);
          forward_fin = false;
          guard.headers_forwarded = static_cast<size_t>(total_length);
          guard.held_data.assign(
              data.begin() + static_cast<std::ptrdiff_t>(total_length),
              data.end());
          guard.held_fin = fin;
        }
      }
    } else {
      // フレームヘッダー分割の後半。先頭最大 16 バイトで解釈を試みる
      // (種別・長さとも最大 8 バイト varint のため 16 バイトで足りる)
      size_t prefix_size = guard.parse_prefix.size();
      size_t take_from_data = 0;
      if (prefix_size < 16) {
        take_from_data = std::min(data.size(), 16 - prefix_size);
      }
      combined_buffer.reserve(prefix_size + take_from_data);
      combined_buffer.insert(combined_buffer.end(), guard.parse_prefix.begin(),
                             guard.parse_prefix.end());
      combined_buffer.insert(
          combined_buffer.end(), data.begin(),
          data.begin() + static_cast<std::ptrdiff_t>(take_from_data));
      uint64_t frame_type = 0;
      uint64_t payload_length = 0;
      size_t header_length = 0;
      bool parsed = try_parse_h3_frame_header(
          combined_buffer.data(), combined_buffer.size(), &frame_type,
          &payload_length, &header_length);
      if (!parsed) {
        if (fin) {
          // 不完全のまま FIN。到着済み全量を nghttp3 に判定させる。ガードは
          // 残す (参照のダングリング防止。FIN 後の到着なしのため実害なし)
          combined_buffer.clear();
          combined_buffer.reserve(prefix_size + data.size());
          combined_buffer.insert(combined_buffer.end(),
                                 guard.parse_prefix.begin(),
                                 guard.parse_prefix.end());
          combined_buffer.insert(combined_buffer.end(), data.begin(),
                                 data.end());
          guard.parse_prefix.clear();
          // 結合バッファの寿命に注意して後段で read_from_nghttp3 に渡す
          // (forward_ptr は combined_buffer を指す)
          guard.header_parsed = false;
          guard.is_headers = false;
          forward_ptr = combined_buffer.data();
          forward_length = combined_buffer.size();
          forward_fin = true;
        } else {
          guard.parse_prefix.insert(guard.parse_prefix.end(), data.begin(),
                                    data.end());
          process_after_read(stream_id, false);
          return data.size();
        }
      } else if (frame_type != kH3FrameTypeHeaders) {
        combined_buffer.clear();
        combined_buffer.reserve(prefix_size + data.size());
        combined_buffer.insert(combined_buffer.end(),
                               guard.parse_prefix.begin(),
                               guard.parse_prefix.end());
        combined_buffer.insert(combined_buffer.end(), data.begin(), data.end());
        guard.parse_prefix.clear();
        guard.header_parsed = true;
        guard.is_headers = false;
        forward_ptr = combined_buffer.data();
        forward_length = combined_buffer.size();
        forward_fin = fin;
      } else {
        uint64_t total_length = header_length + payload_length;
        uint64_t available = static_cast<uint64_t>(prefix_size + data.size());
        // 蓄積済み prefix と今回データの結合がストリーム先頭からの全量となる。
        // 結合の組立後に prefix を消去する (先に消すと蓄積が失われる)
        guard.header_parsed = true;
        guard.is_headers = true;
        guard.headers_total_len = total_length;
        if (available <= total_length) {
          // 全量が HEADERS 範囲内。結合して転送する
          combined_buffer.clear();
          combined_buffer.reserve(prefix_size + data.size());
          combined_buffer.insert(combined_buffer.end(),
                                 guard.parse_prefix.begin(),
                                 guard.parse_prefix.end());
          combined_buffer.insert(combined_buffer.end(), data.begin(),
                                 data.end());
          guard.parse_prefix.clear();
          guard.headers_forwarded = prefix_size + data.size();
          forward_ptr = combined_buffer.data();
          forward_length = combined_buffer.size();
          forward_fin = fin;
        } else {
          // HEADERS 境界を越える。先頭 total_length を転送し、残りを保持する
          size_t need_from_data =
              static_cast<size_t>(total_length - prefix_size);
          combined_buffer.clear();
          combined_buffer.reserve(static_cast<size_t>(total_length));
          combined_buffer.insert(combined_buffer.end(),
                                 guard.parse_prefix.begin(),
                                 guard.parse_prefix.end());
          combined_buffer.insert(
              combined_buffer.end(), data.begin(),
              data.begin() + static_cast<std::ptrdiff_t>(need_from_data));
          guard.parse_prefix.clear();
          guard.headers_forwarded = static_cast<size_t>(total_length);
          guard.held_data.assign(
              data.begin() + static_cast<std::ptrdiff_t>(need_from_data),
              data.end());
          guard.held_fin = fin;
          forward_ptr = combined_buffer.data();
          forward_length = combined_buffer.size();
          forward_fin = false;
        }
      }
    }
  } else if (!guard.is_headers) {
    forward_ptr = data.data();
    forward_length = data.size();
    forward_fin = fin;
  } else {
    uint64_t total_length = guard.headers_total_len;
    uint64_t forwarded = static_cast<uint64_t>(guard.headers_forwarded);
    if (forwarded < total_length) {
      uint64_t remaining = total_length - forwarded;
      if (static_cast<uint64_t>(data.size()) <= remaining) {
        forward_ptr = data.data();
        forward_length = data.size();
        forward_fin = fin;
        guard.headers_forwarded += data.size();
      } else {
        forward_ptr = data.data();
        forward_length = static_cast<size_t>(remaining);
        forward_fin = false;
        guard.headers_forwarded = static_cast<size_t>(total_length);
        guard.held_data.assign(
            data.begin() + static_cast<std::ptrdiff_t>(remaining), data.end());
        guard.held_fin = fin;
      }
    } else {
      if (pending_headers_.count(stream_id) > 0) {
        guard.held_data.insert(guard.held_data.end(), data.begin(), data.end());
        guard.held_fin = guard.held_fin || fin;
        fully_held = true;
      } else {
        forward_ptr = data.data();
        forward_length = data.size();
        forward_fin = fin;
      }
    }
  }

  if (fully_held) {
    process_after_read(stream_id, fin);
    flush_unblocked_held_data();
    return data.size();
  }

  // 転送対象が空で FIN もない場合は nghttp3 呼び出しを省略する
  // (全量保持の場合は上で return 済みのため、ここに来るのは空データ等の
  //  no-op のみ)
  nghttp3_ssize consumed = 0;
  bool did_read = false;
  if (forward_ptr != nullptr && (forward_length > 0 || forward_fin)) {
    // 結合バッファ経路では forward_ptr が combined_buffer を指し、
    // forward_length は combined 全量と一致させてある
    consumed =
        read_from_nghttp3(stream_id, forward_ptr, forward_length, forward_fin);
    did_read = true;
  }
  // fin の検知は転送した fin で行い、保持に託した fin は投入時に検知する
  // (契約の詳細は宣言コメントを参照)
  process_after_read(stream_id, forward_fin);
  flush_unblocked_held_data();
  if (did_read && consumed < 0) {
    return 0;
  }
  return data.size();
}

void H3Session::receive_datagram(const std::vector<uint8_t>& data) {
  // WebTransport データグラムは先頭に Quarter Stream ID (varint) が付く
  // 仕様: draft-ietf-webtrans-http3 / RFC 9000 可変長整数
  if (data.empty()) {
    return;
  }

  size_t varint_len = nghttp3_get_uvarintlen(data.data());
  if (varint_len == 0 || varint_len > data.size()) {
    return;
  }

  uint64_t quarter_stream_id = 0;
  nghttp3_get_uvarint(&quarter_stream_id, data.data());

  // セッション ID = Quarter Stream ID * 4。セッション ID はクライアント起動
  // 双方向ストリーム ID に対応する必要があり (draft-ietf-webtrans-http3-16
  // Section 4)、QUIC ストリーム ID の範囲 (RFC 9000 Section 2.1 の
  // 2^62-1 まで) を超えるセッション ID は H3_ID_ERROR (RFC 9114 の
  // アプリケーションエラーコード 0x0108) で接続を閉じる MUST の対象。
  // 構造検証は閉じたセッションの ID を検査対象外とする (Section 4 の
  // "Session IDs that correspond to closed sessions are not considered
  // invalid for the purposes of this check")。配信の要否は下記の終了状態
  // 確認が担う
  constexpr uint64_t max_session_id = (1ULL << 62) - 1;
  uint64_t session_id = quarter_stream_id * 4;
  if (session_id > max_session_id) {
    H3Event event;
    event.type = H3EventType::Error;
    event.error_code = 0x0108;  // H3_ID_ERROR
    event.error_message = "invalid session ID in datagram";
    push_event(std::move(event));
    return;
  }

  // セッション終了を学習したエンドポイントは、終了したセッション ID 宛の
  // データグラムをアプリに配信しない (実装ポリシー。根拠は
  // draft-ietf-webtrans-http3-16 Section 4 の「closed session 宛のデータの
  // 扱いは Section 6 に従う (endpoints handle data for closed sessions as
  // described in Section 6)」と、データグラムは再送されず配信保証がない
  // こと (Section 4.1 / RFC 9221))。受信データストリームの破棄
  // (recv_wt_data_cb) と同じ方針で、session_ids_ のメンバーシップ確認と
  // 受理前 FIN 検知済み集合 (pending_pre_accept_fin_session_ids_ /
  // pre_accept_fin_accepted_session_ids_) の確認を行う。受理前 FIN 検知
  // 済みセッションの確認は、データグラム経路では nghttp3 のバッファリング
  // が無く 2xx 書き出し完了まで session_ids_ に残るため必須である。
  // 一度も確立されていないセッション ID 宛も破棄される (send_datagram の
  // 送信側と同じ意味論)。範囲チェックの後に行う (範囲外 ID は先に
  // H3_ID_ERROR で接続を閉じる。既存の構造検証の挙動維持)。楽観的送受信
  // は妨げない: クライアントは connect 直後に、サーバーは CONNECT リクエ
  // スト受信時 (end_headers_cb) に session_ids_ へ挿入される。ただし
  // サーバー側は CONNECT リクエストの処理完了前 (QPACK デコードブロック中
  // を含む。end_headers_cb 未実行) に届いたデータグラムのみ破棄される
  // (QUIC はデータグラムとストリームデータの到着順序を保証しないため、
  // クライアントの楽観的データグラムが CONNECT より先行到着した場合に
  // 喪失し得る。データグラムは再送されず喪失は無害なため、draft
  // Section 4.6 の SHOULD バッファリングに対する許容された逸脱)。
  // サーバー側の reject_session (非 2xx 拒否) は session_ids_ から削除
  // するため、拒否されたセッション ID 宛のデータグラムは破棄される
  // (Origin 検証失敗の内部 403 経路は session_ids_ への挿入前のため同様)
  if (!is_active_session(static_cast<int64_t>(session_id))) {
    return;
  }

  H3Event event;
  event.type = H3EventType::Datagram;
  event.session_id = static_cast<int64_t>(session_id);
  event.data.assign(data.begin() + static_cast<std::ptrdiff_t>(varint_len),
                    data.end());
  push_event(std::move(event));
}

std::vector<std::tuple<int64_t, std::vector<uint8_t>, bool>>
H3Session::get_streams_to_send() {
  std::vector<std::tuple<int64_t, std::vector<uint8_t>, bool>> result;

  if (!conn_ || closed_) {
    return result;
  }

  // nghttp3 からデータを読み出す
  // 無限ループ防止のため上限を設ける
  constexpr int max_iterations = 1024;
  for (int iteration = 0; iteration < max_iterations; ++iteration) {
    nghttp3_vec vec[8];
    int64_t stream_id = -1;
    int fin = 0;

    nghttp3_ssize sveccnt =
        nghttp3_conn_writev_stream(conn_, &stream_id, &fin, vec, 8);

    if (sveccnt < 0) {
      // nghttp3 の負値 return は接続エラーであり、接続を閉じなければ
      // ならない (nghttp3.h の nghttp3_conn_writev_stream の docstring)。
      // closed_ = true を立てる (receive_stream_data の負値分岐と対称)。
      // Error イベント (nghttp3_strerror) も push してアプリへ通知する
      closed_ = true;
      H3Event event;
      event.type = H3EventType::Error;
      event.error_code = static_cast<uint64_t>(-sveccnt);
      event.error_message = nghttp3_strerror(static_cast<int>(sveccnt));
      push_event(std::move(event));
      break;
    }

    if (stream_id < 0) {
      break;
    }

    // データをコピー
    std::vector<uint8_t> data;
    for (nghttp3_ssize i = 0; i < sveccnt; ++i) {
      data.insert(data.end(), vec[i].base, vec[i].base + vec[i].len);
    }

    // 自側の制御ストリームには draft-17 の SETTINGS_WT_ENABLED を
    // 追加する。nghttp3 は draft-16 の codepoint (0x2c7cf000) しか
    // 送出しないため、既存の互換 codepoint を残したまま追加する
    // (draft-ietf-webtrans-http3-17 Section 7.1)。既存の codepoint を
    // 置き換えると Chromium / Firefox (draft-02) や WebKit (draft-14/15)
    // が WebTransport を認識できなくなる
    if (stream_id == control_stream_id_ && !local_settings_rewritten_) {
      local_settings_rewritten_ = try_add_wt_enabled_draft17(data);
    }

    if (!data.empty() || fin) {
      result.emplace_back(stream_id, std::move(data), fin != 0);
    }

    // 送信済みを通知
    size_t total = 0;
    for (nghttp3_ssize i = 0; i < sveccnt; ++i) {
      total += vec[i].len;
    }
    // 進捗がない場合は打ち切る (WOULDBLOCK 相当)
    if (total == 0 && fin == 0) {
      break;
    }
    if (total > 0) {
      nghttp3_conn_add_write_offset(conn_, stream_id, total);
      // 書き出したデータを nghttp3 の送信バッファから解放する
      // QUIC (ngtcp2) が再送用データを保持するため、ACK を待たずに
      // 解放してよい。この呼び出しで acked_stream_data コールバックが
      // 発火し、stream_buffers_ が解放される
      nghttp3_conn_add_ack_offset(conn_, stream_id, total);
    } else if (fin) {
      // FIN のみの場合も offset 0 を通知する
      nghttp3_conn_add_write_offset(conn_, stream_id, 0);
      nghttp3_conn_add_ack_offset(conn_, stream_id, 0);
    }
  }

  // 受理前 FIN を検知して受理済みのセッションを、2xx レスポンスの書き出し
  // 完了後に close_stream で後始末する。未送信の 2xx を破棄しないため、
  // stream_flushed で書き出し完了を確認してから実行する (accept_session 直後
  // は 0、get_streams_to_send で書き出し後に 1 になる。存在しないストリーム
  // も 1 を返すため、受理済み集合との組み合わせで判定する)。書き出しが
  // 完了しない間 (フロー制御等) はセッション ID が残るが、送信は
  // send_datagram / open_stream で拒否済みのため実害はない
  for (auto it = pre_accept_fin_accepted_session_ids_.begin();
       it != pre_accept_fin_accepted_session_ids_.end();) {
    int64_t session_id = *it;
    if (nghttp3_conn_is_stream_flushed(conn_, session_id) == 1) {
      it = pre_accept_fin_accepted_session_ids_.erase(it);
      close_stream(session_id, 0);
    } else {
      ++it;
    }
  }

  return result;
}

std::vector<std::vector<uint8_t>> H3Session::get_datagrams_to_send() {
  std::vector<std::vector<uint8_t>> result(pending_datagrams_.begin(),
                                           pending_datagrams_.end());
  pending_datagrams_.clear();
  return result;
}

bool H3Session::is_valid_local_uni_stream_id(int64_t stream_id) const {
  // QUIC varint の最大値チェック
  constexpr int64_t max_varint = (1LL << 62) - 1;
  if (stream_id < 0 || stream_id > max_varint) {
    return false;
  }
  // 単方向ストリームかチェック (クライアント: %4==2, サーバー: %4==3)
  return is_server_ ? stream_id % 4 == 3 : stream_id % 4 == 2;
}

void H3Session::bind_control_stream(int64_t stream_id) {
  if (!conn_) {
    return;
  }
  if (!is_valid_local_uni_stream_id(stream_id)) {
    return;
  }
  control_stream_id_ = stream_id;
  nghttp3_conn_bind_control_stream(conn_, stream_id);
}

void H3Session::bind_qpack_encoder_stream(int64_t stream_id) {
  if (!conn_) {
    return;
  }
  if (!is_valid_local_uni_stream_id(stream_id)) {
    return;
  }
  qpack_encoder_stream_id_ = stream_id;
  // 両方のストリーム ID が有効な場合のみバインドする
  if (qpack_decoder_stream_id_ >= 0) {
    nghttp3_conn_bind_qpack_streams(conn_, qpack_encoder_stream_id_,
                                    qpack_decoder_stream_id_);
  }
}

void H3Session::bind_qpack_decoder_stream(int64_t stream_id) {
  if (!conn_) {
    return;
  }
  if (!is_valid_local_uni_stream_id(stream_id)) {
    return;
  }
  qpack_decoder_stream_id_ = stream_id;
  if (qpack_encoder_stream_id_ >= 0) {
    nghttp3_conn_bind_qpack_streams(conn_, qpack_encoder_stream_id_,
                                    qpack_decoder_stream_id_);
  }
}

bool H3Session::connect(int64_t stream_id,
                        const std::string& url,
                        const std::string& origin) {
  if (!conn_ || is_server_) {
    return false;
  }
  // QPACK ストリームがバインドされていない場合は false を返す
  // nghttp3 は tx.qenc が設定されていることを assert する
  if (qpack_encoder_stream_id_ < 0 || qpack_decoder_stream_id_ < 0) {
    return false;
  }
  // ストリーム ID の検証
  // クライアント起動の双方向ストリームである必要がある (stream_id % 4 == 0)
  constexpr int64_t max_varint = (1LL << 62) - 1;
  if (stream_id < 0 || stream_id > max_varint || stream_id % 4 != 0) {
    return false;
  }

  // URL をパース (`://` を含まない URL は失敗)
  std::string authority;
  std::string path;
  if (!bindings::parse_authority_path(url, &authority, &path)) {
    return false;
  }

  // WebTransport CONNECT リクエストヘッダー
  // ヘッダー名は静的文字列リテラルを使用
  static const char* header_method = ":method";
  static const char* header_scheme = ":scheme";
  static const char* header_authority = ":authority";
  static const char* header_path = ":path";
  static const char* header_protocol = ":protocol";
  static const char* header_origin = "origin";

  std::string method = "CONNECT";
  std::string scheme = "https";
  std::string protocol = "webtransport-h3";

  std::vector<nghttp3_nv> nva = {
      {reinterpret_cast<uint8_t*>(const_cast<char*>(header_method)),
       reinterpret_cast<uint8_t*>(const_cast<char*>(method.data())),
       strlen(header_method), method.size(), NGHTTP3_NV_FLAG_NONE},
      {reinterpret_cast<uint8_t*>(const_cast<char*>(header_scheme)),
       reinterpret_cast<uint8_t*>(const_cast<char*>(scheme.data())),
       strlen(header_scheme), scheme.size(), NGHTTP3_NV_FLAG_NONE},
      {reinterpret_cast<uint8_t*>(const_cast<char*>(header_authority)),
       reinterpret_cast<uint8_t*>(authority.data()), strlen(header_authority),
       authority.size(), NGHTTP3_NV_FLAG_NONE},
      {reinterpret_cast<uint8_t*>(const_cast<char*>(header_path)),
       reinterpret_cast<uint8_t*>(path.data()), strlen(header_path),
       path.size(), NGHTTP3_NV_FLAG_NONE},
      {reinterpret_cast<uint8_t*>(const_cast<char*>(header_protocol)),
       reinterpret_cast<uint8_t*>(const_cast<char*>(protocol.data())),
       strlen(header_protocol), protocol.size(), NGHTTP3_NV_FLAG_NONE},
  };

  // draft-ietf-webtrans-http3-16 Section 3.2: 非ブラウザクライアントでは
  // OPTIONAL。将来改訂される可能性がある
  if (!origin.empty()) {
    nva.push_back({reinterpret_cast<uint8_t*>(const_cast<char*>(header_origin)),
                   reinterpret_cast<uint8_t*>(const_cast<char*>(origin.data())),
                   strlen(header_origin), origin.size(), NGHTTP3_NV_FLAG_NONE});
  }

  // WebTransport 専用の submit 関数を使用
  int rv = nghttp3_conn_submit_wt_request(conn_, stream_id, nva.data(),
                                          nva.size(), nullptr);
  if (rv != 0) {
    return false;
  }

  // セッション ID を記録
  session_ids_.insert(stream_id);

  return true;
}

bool H3Session::accept_session(int64_t stream_id) {
  if (!conn_ || !is_server_) {
    return false;
  }
  // QPACK ストリームがバインドされていない場合は false を返す
  // nghttp3 は tx.qenc が設定されていることを assert する
  if (qpack_encoder_stream_id_ < 0 || qpack_decoder_stream_id_ < 0) {
    return false;
  }

  // session_ids_ に含まれないセッション (reject_session の非 2xx 拒否で
  // 削除済み・close_session / WT_CLOSE_SESSION 受信で終了済み・存在しない
  // ID 等) は受理不可能のため false を返す (誤用の明示)。サーバー側の
  // session_ids_ への挿入は end_headers_cb が SESSION_READY の発火より前
  // に行うため、正常フロー (SESSION_READY 受信 → accept_session) の
  // セッションは必ず含まれ、影響しない。非 2xx で拒否されたセッションは
  // 一度も確立されていない (draft-ietf-webtrans-http3-16 Section 3.2 の
  // 「サーバーの視点では、2xx 応答を送信した時点でセッションが確立される」)
  // ため、誤用経路で submit / confirm に進むと受理前にバッファされた
  // WT_CLOSE_SESSION カプセルが処理されて SessionClosed が発火し、終了通知
  // の意味論に反する (バッファされたカプセルの処理は confirm 時のみ。
  // 下記の confirm 処理の説明を参照)。ガードにより submit / confirm に
  // 進まないため、カプセルは処理されず SessionClosed も積まれず、拒否時に
  // reject_session が submit した非 2xx 応答はそのまま送出される (誤用時も
  // 拒否の通知が失われない。draft-ietf-webtrans-http3-16 Section 3.2 の
  // 「受理前に届いたカプセルは受理されれば処理され、拒否されれば破棄される」)
  if (session_ids_.count(stream_id) == 0) {
    return false;
  }

  // 200 OK レスポンス
  // ヘッダー名と値は静的文字列リテラルを使用
  static const char* header_status = ":status";
  static const char* value_status = "200";

  std::vector<nghttp3_nv> nva = {
      {reinterpret_cast<uint8_t*>(const_cast<char*>(header_status)),
       reinterpret_cast<uint8_t*>(const_cast<char*>(value_status)),
       strlen(header_status), strlen(value_status), NGHTTP3_NV_FLAG_NONE},
  };

  // WebTransport セッション用のレスポンスを送信
  // nghttp3_conn_submit_wt_response を使用 (end_headers コールバック外なので)
  int rv =
      nghttp3_conn_submit_wt_response(conn_, stream_id, nva.data(), nva.size());
  if (rv != 0) {
    return false;
  }

  // 受理前 FIN を検知済みのセッションは、2xx レスポンスの書き出し完了後に
  // close_stream で後始末する (get_streams_to_send 内で stream_flushed を
  // 確認してから実行)。受理前の close_stream は submit_wt_response が
  // NGHTTP3_ERR_STREAM_NOT_FOUND になり、クライアントがセッション確立を
  // 認識できなくなるため、受理後の遅延処理が必要。
  //
  // 移行は confirm より前に行う: 受理前にバッファされた WT_CLOSE_SESSION
  // カプセルは confirm の処理中 (process_blocked_wt_stream_data) に同期
  // 処理されて recv_wt_close_session_cb が発火する (draft-ietf-webtrans
  // -http3-16 Section 3.2 の「A server MUST NOT process these bytes as
  // capsules until it sends a 2xx response accepting the session」)。
  // その時点で移行済み (pre_accept_fin_accepted_session_ids_ に含まれる) に
  // しておくと、recv_wt_close_session_cb の破棄記録 (未送信 2xx の破棄)
  // が成立する (confirm 失敗時の戻しは下記の失敗分岐を参照)
  bool pre_accept_fin_detected = false;
  if (pending_pre_accept_fin_session_ids_.count(stream_id) > 0) {
    pre_accept_fin_detected = true;
    pending_pre_accept_fin_session_ids_.erase(stream_id);
    pre_accept_fin_accepted_session_ids_.insert(stream_id);
  }

  // WebTransport セッションを確認済みとしてマーク
  // end_headers コールバック外で submit_wt_response を呼んだ場合は必須。
  // 上記のとおり confirm の処理中に recv_wt_close_session_cb が発火し得る。
  // 発火時の破棄記録条件 (recv_wt_close_session_cb の判定) に使うため、
  // 処理中のセッション ID を記録しておく (処理後は必ず -1 に戻す)
  accepting_session_id_ = stream_id;
  rv = nghttp3_conn_server_confirm_wt_session(conn_, stream_id, UINT64_MAX);
  accepting_session_id_ = -1;

  // confirm の処理中に受理前バッファの WT_CLOSE_SESSION カプセルが不正と
  // 判定されると、nghttp3 は WT セッションを CLOSED にして CONNECT ストリーム
  // を H3_MESSAGE_ERROR で abort する (nghttp3 1.20.0 以降は confirm が 0 を
  // 返すため、reset_stream_cb の記録で検知する)
  const bool wt_message_error_during_confirm =
      pending_wt_message_error_session_ids_.count(stream_id) > 0;
  process_pending_wt_message_error_sessions();

  if (rv != 0) {
    // 移行済みエントリを pending に戻す: 除去すると終了学習済みセッション
    // への送信ブロック (send_datagram / open_stream のメンバーシップ確認)
    // が解除され、draft-ietf-webtrans-http3-16 Section 6 の MUST (終了を
    // 学習したエンドポイントは新しいデータグラム・ストリームを送信しない)
    // に反する窓が開くため。recv_wt_close_session_cb が発火済みの場合は
    // 破棄記録もここで処理する (confirm 成功時と同じく 2xx の書き出し前に
    // 破棄する。未記録なら no-op)
    if (pre_accept_fin_detected) {
      pre_accept_fin_accepted_session_ids_.erase(stream_id);
      pending_pre_accept_fin_session_ids_.insert(stream_id);
    }
    // confirm の処理中に受理前バッファの WT_CLOSE_SESSION が処理されて不正と
    // 判定された場合のリセット処理:
    // - 不正 UTF-8 は recv_wt_close_session_cb 内で検知され保留される
    //   (コールバックの非 0 戻りが NGHTTP3_ERR_CALLBACK_FAILURE として
    //   confirm の失敗へ合流する)
    // - 1024 バイト超 (および 4 バイト未満の不正な長さ) のカプセルは
    //   コールバック非発火のため保留は未設定で、confirm 自体が
    //   NGHTTP3_ERR_WT_MESSAGE_ERROR (以前の nghttp3 は
    //   NGHTTP3_ERR_H3_MESSAGE_ERROR) で失敗する
    // どちらも draft-17 Section 6 の MUST (H3_MESSAGE_ERROR でのリセット) を
    // 満たすため、当該セッション ID でリセット処理を実行する
    if (rv == NGHTTP3_ERR_H3_MESSAGE_ERROR ||
        rv == NGHTTP3_ERR_WT_MESSAGE_ERROR ||
        pending_wt_close_session_error_session_id_.has_value()) {
      int64_t error_session_id =
          pending_wt_close_session_error_session_id_.value_or(stream_id);
      pending_wt_close_session_error_session_id_.reset();
      handle_wt_close_session_error(error_session_id);
    }
    discard_stale_2xx();
    return false;
  }

  if (wt_message_error_during_confirm) {
    // 受理は試みたが、confirm 中に受理前バッファの WT_CLOSE_SESSION が不正と
    // 判定されてセッションが閉じた (2xx は process_pending_wt_message_error_
    // sessions が書き込みを停止して送出しない)。受理できなかったものとして
    // false を返す
    discard_stale_2xx();
    return false;
  }

  // セッション ID は CONNECT リクエスト受信時 (end_headers_cb) に挿入
  // 済みのため、ここでは再挿入しない。confirm の処理中に
  // recv_wt_close_session_cb が発火して session_ids_ から削除された
  // セッションを再挿入すると、削除済みセッションが復活して
  // send_datagram / open_stream の窓が開き、遅延クローズとの SessionClosed
  // 二重発火も残る

  // confirm の処理中に受理前バッファの WT_CLOSE_SESSION が処理されて破棄
  // 記録されたセッションの未送信 2xx を破棄する。receive_stream_data の
  // 後段の破棄処理は read_stream2 からの復帰後にしか実行されないため、
  // そのままでは accept_session 直後に呼ばれる get_streams_to_send が 2xx
  // を先に書き出してしまう。accept_session はアプリ呼び出しであり nghttp3
  // コールバック内ではないため、ここで直接 close_stream できる。ここで
  // 処理されるのは confirm 経由の記録のみであり、遅延クローズ経由の記録
  // (receive_stream_data の後段) は read_stream2 からの復帰時に処理済みの
  // ため、二重の close_stream は発生しない
  discard_stale_2xx();

  // 受理確定を記録し、受理前バッファの計数を終了する。confirm の処理中に
  // WT_CLOSE_SESSION が処理されて session_ids_ から削除されたセッションは
  // 挿入しない (終了済みセッションを受理済みとして残さない)
  if (session_ids_.count(stream_id) > 0) {
    accepted_session_ids_.insert(stream_id);
  }
  forget_pre_accept_session(stream_id);

  return true;
}

void H3Session::reject_session(int64_t stream_id, int status_code) {
  if (!conn_ || !is_server_) {
    return;
  }

  // status_code を検証する: HTTP status code (RFC 9110 Section 15) として
  // 意味を持つ 200-599 のみを許容する。1xx は中間応答であり拒否応答では
  // ない (RFC 9110 Section 15.2)。また nghttp3_conn_submit_response は 1xx
  // 応答を FIN 付きで送出するため、ピアの nghttp3 は最終応答を欠いた HTTP
  // メッセージとして NGHTTP3_ERR_MALFORMED_HTTP_MESSAGING で接続を閉じる
  // (nghttp3 の d4beb5d「Fix end_headers and end_trailers called with fin
  // before cl check」)。誤用で接続を壊さないよう副作用の前に弾く。
  // 例外は nanobind の既定翻訳で ValueError になる
  if (status_code < 200 || status_code >= 600) {
    throw std::invalid_argument(
        "reject_session status_code must be in range 200-599");
  }

  // QPACK ストリームがバインドされていない場合は何もしない
  // nghttp3 は tx.qenc が設定されていることを assert する
  if (qpack_encoder_stream_id_ < 0 || qpack_decoder_stream_id_ < 0) {
    return;
  }

  // ヘッダー名は静的文字列リテラルを使用
  static const char* header_status = ":status";
  static const char* header_allow = "allow";
  static const char* allow_connect = "CONNECT";
  // ステータスコード値は submit_response 呼び出し中有効である必要がある
  std::string status_value = std::to_string(status_code);

  std::vector<nghttp3_nv> nva = {
      {reinterpret_cast<uint8_t*>(const_cast<char*>(header_status)),
       reinterpret_cast<uint8_t*>(status_value.data()), strlen(header_status),
       status_value.size(), NGHTTP3_NV_FLAG_NONE},
  };

  // RFC 9110 Section 15.5.6 は 405 応答に Allow ヘッダーを含めることを
  // MUST とする。WebTransport エンドポイントが受け付ける唯一のメソッドは
  // CONNECT であるため、405 のときのみ Allow: CONNECT を載せる
  // (非 WebTransport リクエストへの 405 応答にも同じ値が載る)
  if (status_code == 405) {
    nva.push_back({reinterpret_cast<uint8_t*>(const_cast<char*>(header_allow)),
                   reinterpret_cast<uint8_t*>(const_cast<char*>(allow_connect)),
                   strlen(header_allow), strlen(allow_connect),
                   NGHTTP3_NV_FLAG_NONE});
  }

  // submit_response の成否を確認する (失敗時は未送出のまま)
  (void)nghttp3_conn_submit_response(conn_, stream_id, nva.data(), nva.size(),
                                     nullptr);

  // 非 2xx 応答で拒否されたセッションは一度も確立されていない
  // (draft-ietf-webtrans-http3-16 Section 3.2) ため、SessionClosed は発火
  // しない (黙って削除)。削除により、以後の send_datagram / open_stream /
  // receive_datagram がメンバーシップ確認で塞がれる。受理前 FIN 検知済み
  // セッション (pending_pre_accept_fin_session_ids_) のエントリも除去する
  // (拒否されたセッションは accept_session による移行が発生しないため、
  // 除去しないと残留する)。2xx を渡した場合は削除しない (2xx 送出は
  // Section 3.2 の確立条件。受理前 FIN 検知済みセッションに 2xx を渡した
  // 場合は pending 集合のエントリが残り、送信がブロックされ続ける)。
  // accept_session で受理済みのセッションに呼んだ場合は未定義 (誤用)
  if (status_code / 100 != 2) {
    session_ids_.erase(stream_id);
    pending_pre_accept_fin_session_ids_.erase(stream_id);
    accepted_session_ids_.erase(stream_id);
    forget_pre_accept_session(stream_id);
    // 保留した受理前 FIN は、セッションのエントリを削除した後は届ける先が
    // 無いため破棄する (nghttp3 のストリームは接続終了まで残るが、これは
    // 受理前 FIN を検知してから拒否した場合の既存の制約と同じである)
    held_server_bidi_fin_stream_ids_.erase(stream_id);
  }
}

bool H3Session::verify_origin(
    const std::vector<std::pair<std::string, std::string>>& headers) const {
  // 許可リストが空 (未設定) の場合は従来どおり全オリジンを受理する
  if (config_.allowed_origins.empty()) {
    return true;
  }

  // Origin ヘッダーが無いリクエストは受理する
  // (draft-ietf-webtrans-http3-16 Section 3.2: 非ブラウザクライアントでは
  // OPTIONAL)
  std::string origin;
  bool has_origin = false;
  bool multiple_origins = false;
  for (const auto& header : headers) {
    if (header.first == "origin") {
      if (has_origin) {
        multiple_origins = true;
      }
      has_origin = true;
      origin = header.second;
    }
  }

  // 複数・空値の Origin は検証失敗として扱う (RFC 6454 の serialized
  // origin は単一かつ非空)
  if (multiple_origins || (has_origin && origin.empty())) {
    return false;
  }

  if (!has_origin) {
    return true;
  }

  for (const auto& allowed_origin : config_.allowed_origins) {
    if (origin == allowed_origin) {
      return true;
    }
  }
  return false;
}

// WebTransport データストリーム用の read_data コールバック
// stream_buffers_ からデータを取得して返す
static nghttp3_ssize wt_data_read_callback(
    nghttp3_conn* /*conn*/,
    int64_t stream_id,
    nghttp3_vec* vec,
    size_t veccnt,
    uint32_t* pflags,
    void* conn_user_data,
    void* /*stream_user_data*/) noexcept {
  if (veccnt == 0 || !conn_user_data) {
    return NGHTTP3_ERR_WOULDBLOCK;
  }

  auto* session = static_cast<H3Session*>(conn_user_data);
  return session->read_data_callback(stream_id, vec, veccnt, pflags);
}

bool H3Session::open_stream(int64_t session_id,
                            int64_t stream_id,
                            bool is_unidirectional) {
  if (!conn_) {
    return false;
  }

  // QUIC varint の最大値チェック
  constexpr int64_t max_varint = (1LL << 62) - 1;
  if (stream_id < 0 || stream_id > max_varint) {
    return false;
  }
  if (session_id < 0 || session_id > max_varint) {
    return false;
  }

  // セッション終了を学習したエンドポイントは新しいストリームを開いては
  // ならない (draft-ietf-webtrans-http3-16 Section 6 の MUST 「it MUST NOT
  // send any new datagrams or open any new streams」)。close_session
  // (WT_CLOSE_SESSION 送出) と recv_wt_close_session_cb (WT_CLOSE_SESSION
  // 受信) は session_ids_ からセッション ID を削除するが、nghttp3 の
  // CONNECT ストリームはストリームテーブルに残存し wt.session も解放され
  // ないため、現在の依存 nghttp3 でも close_wt_session 後の
  // open_wt_data_stream は成功し得る。session_ids_ のメンバーシップ確認で
  // 終了したセッション ID へのストリーム開放を実効的に拒否する (WT_CLOSE
  // _SESSION 受信後は nghttp3 側でも拒否されるが、全経路を一貫して拒否
  // する)。受理前 FIN を検知したセッション (終了を学習済みだが
  // close_stream による後始末前。この間は session_ids_ に含まれたまま)
  // も同様に拒否する。close_stream による CONNECT ストリームのクローズ
  // 経路は、nghttp3 側でも CONNECT ストリームが削除されて
  // open_wt_data_stream が失敗する。楽観的オープン
  // (draft-ietf-webtrans-http3-16 Section 4) は妨げない: クライアントは
  // connect 直後に session_ids_ へ挿入されるため
  if (!is_active_session(session_id)) {
    return false;
  }

  // nghttp3 はストリームタイプをアサーションでチェックする。
  // 開けるのは自起点ストリームのみ (クライアント: client_bidi (%4==0) と
  // client_uni (%4==2)、サーバー: server_bidi (%4==1) と server_uni (%4==3))
  int mod = stream_id % 4;
  if (is_server_) {
    // サーバーは server_bidi と server_uni のみ許可
    if (mod != 1 && mod != 3) {
      return false;
    }
  } else {
    // クライアントは client_bidi と client_uni のみ許可
    if (mod != 0 && mod != 2) {
      return false;
    }
  }

  // 同じ stream_id の二重オープンは nghttp3 の assert に到達するため拒否する
  if (stream_info_.count(stream_id) > 0) {
    return false;
  }

  // nghttp3 が既に管理するストリーム (CONNECT ストリーム・制御ストリーム・
  // QPACK ストリーム) との ID 衝突も assert に到達するため拒否する。存在
  // するストリームへの open_wt_data_stream はリモート起点双方向の場合のみ
  // 書き込み登録として許されるが、open_stream は自起点の新規オープンのみ
  // 扱うため一律で拒否する
  if (session_ids_.count(stream_id) > 0 || stream_id == control_stream_id_ ||
      stream_id == qpack_encoder_stream_id_ ||
      stream_id == qpack_decoder_stream_id_) {
    return false;
  }

  // nghttp3 に WebTransport データストリームを登録
  // nghttp3 が WT ヘッダ (ストリームタイプ + セッション ID) を出力する
  nghttp3_data_reader dr;
  dr.read_data = wt_data_read_callback;

  int rv = nghttp3_conn_open_wt_data_stream(conn_, session_id, stream_id, &dr,
                                            nullptr);
  if (rv != 0) {
    return false;
  }

  // ストリーム情報を記録
  StreamInfo info;
  info.stream_id = stream_id;
  info.session_id = session_id;
  info.is_unidirectional = is_unidirectional;
  info.is_incoming = false;
  info.is_write_registered = true;

  stream_info_[stream_id] = info;

  return true;
}

void H3Session::send_stream_data(int64_t stream_id,
                                 const std::vector<uint8_t>& data,
                                 bool fin) {
  if (!conn_) {
    return;
  }

  // 書き込み側シャットダウン済みのストリームは no-op とする。nghttp3 は
  // SHUT_WR のストリームを送出対象にしないが、no-op にしないと未送信データが
  // stream_buffers_ に積み上がったまま接続終了まで残る
  // (Http3Connection::send_data と同じ扱い)
  if (shutdown_stream_ids_.count(stream_id) > 0) {
    return;
  }

  // stream_info_ に未登録のストリームへの送信はセッション ID を復元できない
  // ため黙って無視する。セッション ID 集合の先頭要素をフォールバックに使う
  // と、複数セッション時に誤ったセッションへデータが属し得るため使わない
  auto it = stream_info_.find(stream_id);
  if (it == stream_info_.end()) {
    return;
  }

  // 書き込み未登録のストリーム (受信済みのリモート起動ストリーム等) は
  // エントリのセッション ID で登録を試み、成功した場合のみ送信する
  if (!it->second.is_write_registered) {
    // 受信済みの単方向ストリーム (クライアント起点 %4==2 / サーバー起点
    // %4==3) は送信方向が一方向のみ (RFC 9000 Section 2.1) のため、書き込み
    // 登録すると nghttp3 の方向性の assert がデバッグビルドで発火して
    // abort し得る。受信済み単方向ストリームへの送信は黙って無視する
    // (未登録ストリームへの送信が無視されるのと同じ扱い。自側で
    // open_stream した単方向ストリームは is_write_registered が true のため
    // この分岐に入らない)
    if (it->second.is_unidirectional) {
      return;
    }
    nghttp3_data_reader dr;
    dr.read_data = wt_data_read_callback;

    int rv = nghttp3_conn_open_wt_data_stream(conn_, it->second.session_id,
                                              stream_id, &dr, nullptr);
    if (rv != 0) {
      return;
    }
    // open_wt_data_stream は同期コールバックを呼ばないため、登録成功後も
    // it は stream_info_ のエントリを指したまま有効である
    it->second.is_write_registered = true;
  }

  // ストリームバッファに追加
  StreamBuffer buf;
  buf.data = data;
  buf.fin = fin;
  stream_buffers_[stream_id].push_back(std::move(buf));

  // nghttp3 にデータが利用可能になったことを通知
  // これにより read_data コールバックが呼ばれるようになる
  nghttp3_conn_resume_stream(conn_, stream_id);
}

nghttp3_ssize H3Session::read_data_callback(int64_t stream_id,
                                            nghttp3_vec* vec,
                                            size_t veccnt,
                                            uint32_t* pflags) noexcept {
  if (veccnt == 0) {
    return 0;
  }

  auto it = stream_buffers_.find(stream_id);
  if (it == stream_buffers_.end() || it->second.empty()) {
    return NGHTTP3_ERR_WOULDBLOCK;
  }

  auto& buffers = it->second;

  // 送信済み (offset 済み) で FIN なしのバッファはスキップして次へ進む
  // (ここで pop_front すると ALIEN 参照中のバッファが free され、
  //  ダングリングポインタになるため、削除は acked_stream_data_cb に任せる)
  for (auto itb = buffers.begin(); itb != buffers.end(); ++itb) {
    auto& front = *itb;
    size_t remaining = front.data.size() - front.offset;
    if (remaining == 0) {
      if (front.fin) {
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
        // 読み出し済みの空エントリを削除する
        // データ量 0 のため acked_stream_data コールバックは発火せず、
        // ACK 経路では解放されない
        // ここでは vec を返していないため erase しても安全。
        // 先頭とは限らないため位置のイテレータで消す
        buffers.erase(itb);
        if (buffers.empty()) {
          stream_buffers_.erase(it);
        }
        return 0;
      }
      continue;
    }

    vec[0].base = const_cast<uint8_t*>(front.data.data() + front.offset);
    vec[0].len = remaining;
    front.offset = front.data.size();

    // 末尾バッファかつ FIN なら EOF を付ける
    if (front.fin && std::next(itb) == buffers.end()) {
      *pflags |= NGHTTP3_DATA_FLAG_EOF;
    }

    return 1;
  }

  return NGHTTP3_ERR_WOULDBLOCK;
}

void H3Session::send_datagram(int64_t session_id,
                              const std::vector<uint8_t>& data) {
  // セッション終了を学習したエンドポイントは新しいデータグラムを送信しては
  // ならない (draft-ietf-webtrans-http3-16 Section 6 の MUST 「it MUST NOT
  // send any new datagrams or open any new streams」)。session_ids_ から
  // セッション ID が削除される経路 (close_stream による CONNECT ストリーム
  // のクローズ / close_session / recv_wt_close_session_cb / end_headers_cb
  // での非 2xx 応答受信 / サーバー側の reject_session による非 2xx 拒否) は
  // すべて session_ids_ のメンバーシップ確認に
  // 依存するため、メンバーシップ確認で session_ids_ に含まれないセッション
  // ID への送信を黙って無視する (open_stream は失敗を false で返すのに対し、
  // 本対応は void のまま黙って無視する。機構も異なる: open_stream は
  // nghttp3 のエラー返却に依存し、本対応は session_ids_ の直接確認)。
  // 受理前 FIN を検知したセッション (終了を学習済みだが close_stream による
  // 後始末前) も同様に無視する。楽観的送信 (draft-ietf-webtrans-http3-16
  // Section 4) は妨げない: クライアントは connect 直後に、サーバーは
  // CONNECT リクエスト受信時 (end_headers_cb) に session_ids_ へ挿入される
  if (!is_active_session(session_id)) {
    return;
  }

  // Quarter Stream ID = Session ID / 4 を nghttp3 の varint でエンコードする
  uint64_t quarter_stream_id = static_cast<uint64_t>(session_id) / 4;
  size_t varint_len = nghttp3_put_uvarintlen(quarter_stream_id);

  std::vector<uint8_t> datagram(varint_len + data.size());
  nghttp3_put_uvarint(datagram.data(), quarter_stream_id);
  std::copy(data.begin(), data.end(),
            datagram.begin() + static_cast<std::ptrdiff_t>(varint_len));

  pending_datagrams_.push_back(std::move(datagram));
}

int64_t H3Session::close_stream(int64_t stream_id, uint64_t error_code) {
  if (!conn_) {
    return -1;
  }

  // QPACK デコードブロック中 fin を検知した保留記録を除去する。ブロック中
  // にリセットされたストリームは end_headers_cb が発火せず、移行条件
  // (session_ids_ への挿入) も成立しないため、そのままでは記録が接続終了
  // まで残留する。ここで除去する (移行済みのストリームは既に erase 済み
  // のため no-op)
  pending_qpack_blocked_fin_stream_ids_.erase(stream_id);
  // フレーム境界ガードの per-stream 状態も除去する。ブロック中にリセット
  // されたストリームの保持データと解釈状態が残留すると、接続終了まで
  // 無界に残る。移行済み・投入済みのストリームは空のため no-op
  headers_guards_.erase(stream_id);
  // 受信中のヘッダーブロックのエントリも除去する。受信途中 (begin_headers_cb が
  // 発火済み・end_headers_cb が未発火) のストリームは、この状態で終了すると
  // 接続終了まで残留する。フィールドセクションの分割到着中はもちろん、
  // QPACK デコードブロック中は nghttp3_conn_close_stream が conn_delete_stream
  // で当該ストリームを qpack_blocked_streams から外す (nghttp3_conn.c) ため
  // ブロック解除後も end_headers_cb は発火せず、この時点で除去する以外に
  // 解放の機会が無い
  pending_headers_.erase(stream_id);

  // セッション ID の復元とバッファ削除は nghttp3 呼び出しより前に行う
  // (nghttp3_conn_close_stream は同期実行される stream_close_cb を呼び、
  // stream_close_cb が stream_info_ からエントリを削除するため)
  int64_t session_id = -1;
  auto it = stream_info_.find(stream_id);
  if (it != stream_info_.end()) {
    session_id = it->second.session_id;
  }
  // WT ヘッダーのみ受信してアプリデータがまだ届いていないストリームは
  // stream_info_ に未登録である (登録は recv_wt_data_cb で行う)。nghttp3 は
  // WT ヘッダー解析時点でストリームとセッションの対応を保持しているため、
  // そこからセッション ID を復元する。これにより、ストリームを開いた直後に
  // データを送らずリセットされた場合も、RESET_STREAM_AT の Reliable Size で
  // WT ヘッダーが配信された後はセッション ID を解決できる。nghttp3 も対応を
  // 持たない (WT ヘッダー未受信) 場合は -1 のまま
  bool session_id_from_nghttp3 = false;
  if (session_id < 0) {
    int64_t wt_session_id =
        nghttp3_conn_get_stream_wt_session_id(conn_, stream_id);
    if (wt_session_id >= 0 && session_ids_.count(wt_session_id) > 0) {
      session_id = wt_session_id;
      session_id_from_nghttp3 = true;
    }
  }
  // CONNECT ストリームは stream_info_ に登録されないため session_ids_ で判定する。
  // セッション ID は CONNECT ストリーム ID そのもの (draft-ietf-webtrans-http3-16
  // Section 2.2)。CONNECT ストリームのリセットはセッション終了の正当な経路
  // (Section 6 のセッション終了条件の 1 つ目)。QUIC のストリーム ID は接続内で
  // 一意なため、session_ids_ に含まれる ID を持つ未登録ストリームは CONNECT
  // ストリームしかあり得ない。nghttp3 がセッション ID を解決できた場合は
  // WT データストリームであるため CONNECT ストリームではない
  bool is_connect_stream =
      (!session_id_from_nghttp3 && it == stream_info_.end() &&
       session_ids_.count(stream_id) > 0);
  if (is_connect_stream) {
    session_id = stream_id;
    // セッションに属するデータストリームの送信バッファを stream_info_ の
    // 走査で削除する。nghttp3_conn_close_stream の同期コールバックで
    // stream_close_cb がエントリごと消すケースに備えた安全網であり、
    // エントリが残ったままなら後段の erase_session_streams が同じバッファ
    // を削除する (実質重複だが無害)。stream_info_ エントリ自体の清掃は
    // nghttp3_conn_close_stream の同期コールバック (reset_stream_cb /
    // stop_sending_cb / stream_close_cb) の後に erase_session_streams で
    // 行う (先に削除すると同期コールバック内のセッション ID 復元が
    // できなくなる)
    for (const auto& pair : stream_info_) {
      if (pair.second.session_id == session_id) {
        stream_buffers_.erase(pair.first);
      }
    }
  }
  // 該当ストリームの送信バッファを削除する (CONNECT ストリームは stream_info_
  // 走査の対象外のため自身のエントリをここで削除する)。リセット後は再送信が
  // 停止するため未送信データを保持する義務がない (RFC 9000 Section 19.4)
  stream_buffers_.erase(stream_id);
  // シャットダウンの記録も削除する。nghttp3 のストリームは破棄されるため、
  // 残しても no-op の判定に使われない
  shutdown_stream_ids_.erase(stream_id);
  // 保留した FIN も破棄する。ストリームの終了後は FIN を渡す先が無く、
  // 残すと接続の寿命まで無界に増える
  held_server_bidi_fin_stream_ids_.erase(stream_id);

  // WT ヘッダー未受信 (stream_info_ に未登録) のストリーム等は
  // NGHTTP3_ERR_STREAM_NOT_FOUND が返るため戻り値は無視し、
  // 復元したセッション ID (復元できない場合は -1) を返す
  (void)nghttp3_conn_close_stream(conn_, stream_id, error_code);
  stream_info_.erase(stream_id);

  if (is_connect_stream) {
    // セッション終了の後始末 (draft-ietf-webtrans-http3-16 Section 6 の
    // セッション終了条件の 1 つ目: CONNECT ストリームのクローズ。リセットと
    // FIN の両方の経路から呼ばれる)。セッションに属するデータストリームの
    // stream_info_ エントリを清掃し、session_ids_ から削除する。清掃は
    // nghttp3_conn_close_stream の同期コールバック (reset_stream_cb /
    // stop_sending_cb / stream_close_cb) の後に行い、コールバック内の
    // セッション ID 復元 (stream_info_ の残存に依存) を壊さない
    erase_session_streams(session_id);
    session_ids_.erase(session_id);
    accepted_session_ids_.erase(session_id);
    forget_pre_accept_session(session_id);

    // セッション終了イベントを発火する。error_message は空とする
    H3Event event;
    event.type = H3EventType::SessionClosed;
    event.session_id = session_id;
    event.error_code = error_code;
    push_event(std::move(event));
  }
  return session_id;
}

uint64_t H3Session::map_send_error_code(int64_t stream_id,
                                        uint64_t error_code) const {
  // draft-ietf-webtrans-http3-16 Section 4.4:
  // データストリームのアプリエラーコードは WT_APPLICATION_ERROR へ
  // リマップする MUST。CONNECT ストリームは HTTP/3 エラーコード空間のまま。
  //
  // 判定は session_ids_ (CONNECT) を除外し、それ以外はリマップする。
  // stream_info_ 有無だけでは不十分: 対向 RESET_STREAM 受信で
  // close_stream が stream_info_ を消した後に、アプリが自側送信を
  // abort するケースでリマップが落ちるため。
  // 内部解放 (open_stream 失敗時の quic.reset_stream 直呼び) は本関数を
  // 経由しない。
  if (error_code > kMaxApplicationErrorCode) {
    throw std::invalid_argument("application error code out of uint32 range");
  }
  if (session_ids_.count(stream_id) > 0) {
    return error_code;
  }
  return webtransport_code_to_http_code(error_code);
}

void H3Session::reset_stream(int64_t stream_id, uint64_t error_code) {
  // nghttp3 への通知は close_stream と同じ。QUIC RESET_STREAM は高レベル側で送る。
  // 送信経路でのみリマップする (close_stream は受信 STREAM_RESET 通知からも
  // 呼ばれる共有関数のため、ここでは触らない)
  uint64_t wire_error_code = map_send_error_code(stream_id, error_code);
  close_stream(stream_id, wire_error_code);
}

void H3Session::shutdown_stream_write(int64_t stream_id) {
  if (!conn_ || closed_) {
    return;
  }

  // nghttp3 に書き込み側の終了を伝える (SHUT_WR フラグを立て、スケジューラから
  // も外す)。QUIC RESET_STREAM は ngtcp2 が送出する
  nghttp3_conn_shutdown_stream_write(conn_, stream_id);
  shutdown_stream_ids_.insert(stream_id);
}

void H3Session::erase_session_streams(int64_t session_id) {
  // 破棄されたストリームの未送信データを接続終了まで保持しない。
  // ローカル送信バッファの破棄は draft-ietf-webtrans-http3-16 Section 6 の
  // セッション終了時のストリーム破棄 (MUST) に反しない
  std::vector<int64_t> streams_to_remove;
  for (const auto& pair : stream_info_) {
    if (pair.second.session_id == session_id) {
      streams_to_remove.push_back(pair.first);
    }
  }
  for (int64_t stream_id : streams_to_remove) {
    stream_buffers_.erase(stream_id);
    stream_info_.erase(stream_id);
    // 破棄されたストリームのシャットダウン記録も残さない (ストリーム ID は
    // 接続内で一意なため、残しても再開しないが、接続の寿命まで無界に増える)
    shutdown_stream_ids_.erase(stream_id);
  }
}

void H3Session::discard_stale_2xx() {
  // 遅延クローズ保留中に WT_CLOSE_SESSION を受信したセッションの未送信
  // 2xx を破棄する。nghttp3 には 2xx のみをキャンセルする API が存在せず、
  // close_stream (nghttp3_conn_close_stream) がストリームの送信キュー全体
  // (未送信 2xx を含む) を破棄する唯一の手段である。
  // pre_accept_fin_accepted_session_ids_ からは先に除去する: 除去しないと、
  // 存在しないストリームは stream_flushed が 1 を返すため、次の
  // get_streams_to_send の遅延クローズループで 2 回目の close_stream が
  // 実行される。現在の依存 nghttp3 では存在しないストリームへの
  // close_stream は NGHTTP3_ERR_STREAM_NOT_FOUND を返して stream_close_cb
  // を発火しないが、nghttp3 の実装変更でイベント個数が変わり得るため、
  // 先に除去して防衛する。close_stream の副作用として stream_close_cb が
  // 発火して STREAM_CLOSED イベント (session_id = -1) が積まれる (既存の
  // 遅延クローズでも同様)。SessionClosed は発火しない (session_ids_ から
  // 削除済みのため)。全走査でよい: 他セッションの保留エントリも破棄対象
  // であり、全走査で破棄されるのが正しい
  for (int64_t session_id : pending_stale_2xx_discard_session_ids_) {
    pre_accept_fin_accepted_session_ids_.erase(session_id);
    close_stream(session_id, 0);
  }
  pending_stale_2xx_discard_session_ids_.clear();
}

void H3Session::handle_wt_close_session_error(int64_t session_id) {
  // WT_CLOSE_SESSION の Application Error Message の不正 (1024 バイト超・
  // 4 バイト未満の不正な長さ・不正 UTF-8。draft-17 Section 6 の MUST:
  // H3_MESSAGE_ERROR での CONNECT ストリームのリセット) のセッション終了処理。呼び出し元は
  // receive_stream_data の負値分岐 (read_stream2 からの復帰後) と
  // accept_session の確認失敗分岐 (アプリ呼び出し) の両方で、nghttp3 の
  // コールバック内からは呼ばれない (再入なし)。
  // リセットの送出手段: nghttp3 の公開 API に CONNECT ストリームの
  // reset_stream_cb を発火させる手段はない (close_stream / close_stream2 は
  // conn_delete_stream を呼ぶのみで、reset_stream_cb は内部の
  // nghttp3_conn_abort_stream のみが発火させる)。そのため QUIC RESET_STREAM
  // の送出は高レベル層の既存変換 (ResetStream イベント →
  // quic_connection.reset_stream) に委ね、ここでイベントを明示 push する。
  // nghttp3 側には close_stream (CONNECT ストリームの消去) で終了を伝える。
  // このとき nghttp3 内部 (conn_unlink_wt_session) が残留データストリームを
  // WT_SESSION_GONE (0x170D7B68) で破棄し (reset_stream_cb / stop_sending_cb
  // 発火)、イベント経由で QUIC 層へ通知される。close_stream はまた
  // SessionClosed イベント (セッション終了の通知) を積む
  if (session_ids_.count(session_id) == 0) {
    // 既に終了を学習済みのセッションは後始末済み (セッション終了の
    // 後始末と SessionClosed の通知は close_stream 側で行われた)。
    // 0x010E 自体の通知は「まだ行っていない」場合があるが、終了済み
    // セッションのリセット送出は意味を成さないため何もしない
    return;
  }
  close_stream(session_id, kH3MessageError);
  H3Event event;
  event.type = H3EventType::ResetStream;
  event.stream_id = session_id;
  event.session_id = session_id;
  event.error_code = kH3MessageError;
  push_event(std::move(event));
}

void H3Session::close_session(int64_t session_id,
                              uint64_t error_code,
                              const std::string& error_message) {
  if (!conn_) {
    return;
  }

  // nghttp3 の WebTransport セッション終了 API を使用
  // WT_CLOSE_SESSION カプセルを送信し、全ストリームを適切にシャットダウン
  // エラーメッセージはバイト単位で 1024 に切り詰めた後、末尾が不完全な
  // UTF-8 シーケンスになる場合は文字境界まで後退させる (draft-17 Section 6
  // の「Senders that truncate an application-supplied message MUST do so at a
  // UTF-8 character boundary」。is_valid_utf8 は切り詰めで生じる不完全な終端
  // を検出する。ASCII のみのメッセージでは従来どおり 1024 バイトで切る。
  // 1024 バイト超のメッセージをそのまま渡すと nghttp3 が
  // NGHTTP3_ERR_INVALID_ARGUMENT を返し、close_session は黙って失敗する)。
  // なお Python str は常に well-formed UTF-8 のため、先頭 1024 バイト内の
  // 不正シーケンスは存在せず、後退は不完全な末尾に対してのみ発生する
  std::string trimmed_message = error_message;
  if (trimmed_message.size() > kMaxApplicationErrorMessageBytes) {
    size_t message_len = kMaxApplicationErrorMessageBytes;
    while (message_len > 0 &&
           !bindings::is_valid_utf8(
               reinterpret_cast<const uint8_t*>(trimmed_message.data()),
               message_len)) {
      message_len -= 1;
    }
    trimmed_message.resize(message_len);
  }
  int rv = nghttp3_conn_close_wt_session(
      conn_, session_id, static_cast<uint32_t>(error_code),
      reinterpret_cast<const uint8_t*>(trimmed_message.data()),
      trimmed_message.size());

  if (rv != 0) {
    return;
  }

  // ローカルのストリーム情報と送信バッファをクリーンアップする
  erase_session_streams(session_id);

  session_ids_.erase(session_id);
  accepted_session_ids_.erase(session_id);
  forget_pre_accept_session(session_id);
  // 保留した受理前 FIN も破棄する (自側の WT_CLOSE_SESSION 送出でセッション
  // は終了しており、FIN を nghttp3 へ届ける必要はない)
  held_server_bidi_fin_stream_ids_.erase(session_id);

  // セッション終了イベント
  H3Event event;
  event.type = H3EventType::SessionClosed;
  event.session_id = session_id;
  event.error_code = error_code;
  event.error_message = trimmed_message;
  push_event(std::move(event));
}

std::optional<H3Event> H3Session::next_event() {
  if (events_.empty()) {
    return std::nullopt;
  }

  H3Event event = std::move(events_.front());
  events_.pop_front();
  return event;
}

std::vector<std::pair<std::string, bool>> H3Session::get_required_streams()
    const {
  std::vector<std::pair<std::string, bool>> result;
  result.emplace_back("control", false);        // 単方向、送信
  result.emplace_back("qpack_encoder", false);  // 単方向、送信
  result.emplace_back("qpack_decoder", false);  // 単方向、送信
  return result;
}

bool H3Session::is_closed() const {
  return closed_;
}

bool H3Session::is_active_session(int64_t session_id) const {
  return session_ids_.count(session_id) > 0 &&
         pending_pre_accept_fin_session_ids_.count(session_id) == 0 &&
         pre_accept_fin_accepted_session_ids_.count(session_id) == 0;
}

bool H3Session::is_webtransport_ready() const {
  // draft-17 Section 3.1: クライアントは SETTINGS を受信するまで CONNECT を
  // 送ってはならない。3 設定 (wt_enabled / enable_connect_protocol /
  // h3_datagram) が draft の規定値 1 の場合のみ有効とする
  return settings_received_ && peer_wt_enabled_ &&
         peer_enable_connect_protocol_ && peer_h3_datagram_;
}

std::vector<int64_t> H3Session::get_session_ids() const {
  return std::vector<int64_t>(session_ids_.begin(), session_ids_.end());
}

std::vector<StreamInfo> H3Session::get_session_streams(
    int64_t session_id) const {
  std::vector<StreamInfo> result;
  for (const auto& pair : stream_info_) {
    if (pair.second.session_id == session_id) {
      result.push_back(pair.second);
    }
  }
  return result;
}

void H3Session::set_max_client_streams_bidi(uint64_t max_streams) {
  if (!conn_ || closed_ || !is_server_) {
    return;
  }
  // 累積最大数は単調増加のみ許可される (nghttp3 は assert で検証するが、
  // 依存ライブラリは Release ビルドでも -DNDEBUG が除去され assert が
  // 本番でも有効なため、C++ 側で減算を拒否する。入口ガード条件のみ
  // Http3Connection::set_max_client_streams_bidi と同じで、減算時の拒否
  // 方式は ValueError とする点が異なる)
  if (max_streams < max_client_streams_bidi_) {
    throw std::invalid_argument("max_streams must be monotonically increasing");
  }
  max_client_streams_bidi_ = max_streams;
  nghttp3_conn_set_max_client_streams_bidi(conn_, max_streams);
}

void H3Session::block_stream(int64_t stream_id) {
  if (!conn_) {
    return;
  }
  nghttp3_conn_block_stream(conn_, stream_id);
}

bool H3Session::unblock_stream(int64_t stream_id) {
  if (!conn_) {
    return false;
  }
  return nghttp3_conn_unblock_stream(conn_, stream_id) == 0;
}

void H3Session::max_concurrent_streams(size_t n) {
  if (!conn_) {
    return;
  }
  nghttp3_conn_set_max_concurrent_streams(conn_, n);
}

std::optional<bool> H3Session::has_stream_buffer(int64_t stream_id) const {
  if (stream_buffers_.find(stream_id) == stream_buffers_.end()) {
    return std::nullopt;
  }
  return true;
}

std::optional<bool> H3Session::has_pending_qpack_blocked_fin_stream(
    int64_t stream_id) const {
  if (pending_qpack_blocked_fin_stream_ids_.count(stream_id) == 0) {
    return std::nullopt;
  }
  return true;
}

std::optional<bool> H3Session::has_pending_headers(int64_t stream_id) const {
  if (pending_headers_.count(stream_id) == 0) {
    return std::nullopt;
  }
  return true;
}

std::optional<int> H3Session::stream_writable(int64_t stream_id) const {
  if (!conn_ || closed_) {
    return std::nullopt;
  }
  return nghttp3_conn_is_stream_writable2(conn_, stream_id);
}

std::optional<int> H3Session::stream_flushed(int64_t stream_id) const {
  if (!conn_ || closed_) {
    return std::nullopt;
  }
  return nghttp3_conn_is_stream_flushed(conn_, stream_id);
}

std::optional<int64_t> H3Session::stream_wt_session_id(
    int64_t stream_id) const {
  if (!conn_ || closed_) {
    return std::nullopt;
  }
  int64_t session_id = nghttp3_conn_get_stream_wt_session_id(conn_, stream_id);
  if (session_id < 0) {
    return std::nullopt;
  }
  return session_id;
}

void H3Session::push_event(H3Event event) {
  events_.push_back(std::move(event));
}

// ========== nghttp3 コールバック実装 ==========

int H3Session::acked_stream_data_cb(nghttp3_conn* /*conn*/,
                                    int64_t stream_id,
                                    uint64_t datalen,
                                    void* conn_user_data,
                                    void* /*stream_user_data*/) noexcept {
  auto* session = static_cast<H3Session*>(conn_user_data);
  if (!session) {
    return 0;
  }

  // ACK されたデータを stream_buffers_ から削除
  auto it = session->stream_buffers_.find(stream_id);
  if (it == session->stream_buffers_.end()) {
    return 0;
  }

  auto& buffers = it->second;
  uint64_t remaining = datalen;

  while (remaining > 0 && !buffers.empty()) {
    auto& front = buffers.front();
    if (front.data.size() <= remaining) {
      remaining -= front.data.size();
      buffers.pop_front();
    } else {
      // 部分的に ACK された場合 (通常は発生しないが念のため)
      front.data.erase(front.data.begin(),
                       front.data.begin() + static_cast<ptrdiff_t>(remaining));
      // 残部が先頭になるため offset を戻す
      front.offset = 0;
      remaining = 0;
    }
  }

  // 空になったエントリを削除する
  if (buffers.empty()) {
    session->stream_buffers_.erase(it);
  }

  return 0;
}

int H3Session::stream_close_cb(nghttp3_conn* conn,
                               int64_t stream_id,
                               uint64_t app_error_code,
                               void* conn_user_data,
                               void* stream_user_data) noexcept {
  (void)conn;
  (void)stream_user_data;

  auto* session = static_cast<H3Session*>(conn_user_data);

  // 受理前ストリームの計数状態を破棄する (拒否済み集合は再投入防止のため
  // 残す)
  session->forget_pre_accept_stream(stream_id);

  // 双方向ストリームのフレーム境界観測状態を破棄する
  session->bidi_frame_observers_.erase(stream_id);

  // ストリーム終了イベント
  H3Event event;
  event.type = H3EventType::StreamClosed;
  event.stream_id = stream_id;
  event.error_code = app_error_code;

  // セッション ID を取得
  auto it = session->stream_info_.find(stream_id);
  if (it != session->stream_info_.end()) {
    event.session_id = it->second.session_id;
    session->stream_info_.erase(it);
  }

  // 終了したストリームのシャットダウン記録を削除する。ストリーム ID は接続内で
  // 一意なため、記録が no-op の判定に使われることはない
  session->shutdown_stream_ids_.erase(stream_id);

  session->push_event(std::move(event));
  return 0;
}

int H3Session::recv_data_cb(nghttp3_conn* conn,
                            int64_t stream_id,
                            const uint8_t* data,
                            size_t datalen,
                            void* conn_user_data,
                            void* stream_user_data) noexcept {
  (void)conn;
  (void)stream_user_data;

  auto* session = static_cast<H3Session*>(conn_user_data);

  H3Event event;
  event.type = H3EventType::StreamData;
  event.stream_id = stream_id;
  event.data.assign(data, data + datalen);

  // セッション ID を取得
  auto it = session->stream_info_.find(stream_id);
  if (it != session->stream_info_.end()) {
    event.session_id = it->second.session_id;
  }

  session->push_event(std::move(event));
  return 0;
}

int H3Session::deferred_consume_cb(nghttp3_conn* conn,
                                   int64_t stream_id,
                                   size_t consumed,
                                   void* conn_user_data,
                                   void* stream_user_data) noexcept {
  (void)conn;
  (void)stream_id;
  (void)consumed;
  (void)conn_user_data;
  (void)stream_user_data;
  return 0;
}

int H3Session::begin_headers_cb(nghttp3_conn* conn,
                                int64_t stream_id,
                                void* conn_user_data,
                                void* stream_user_data) noexcept {
  (void)conn;
  (void)stream_user_data;

  auto* session = static_cast<H3Session*>(conn_user_data);
  session->pending_headers_[stream_id].clear();
  return 0;
}

int H3Session::recv_header_cb(nghttp3_conn* conn,
                              int64_t stream_id,
                              int32_t token,
                              nghttp3_rcbuf* name,
                              nghttp3_rcbuf* value,
                              uint8_t flags,
                              void* conn_user_data,
                              void* stream_user_data) noexcept {
  (void)conn;
  (void)flags;
  (void)stream_user_data;

  auto* session = static_cast<H3Session*>(conn_user_data);

  nghttp3_vec name_vec = nghttp3_rcbuf_get_buf(name);
  nghttp3_vec value_vec = nghttp3_rcbuf_get_buf(value);

  std::string header_name(reinterpret_cast<const char*>(name_vec.base),
                          name_vec.len);
  std::string header_value(reinterpret_cast<const char*>(value_vec.base),
                           value_vec.len);

  session->pending_headers_[stream_id].emplace_back(std::move(header_name),
                                                    std::move(header_value));
  return 0;
}

int H3Session::end_headers_cb(nghttp3_conn* conn,
                              int64_t stream_id,
                              int fin,
                              void* conn_user_data,
                              void* stream_user_data) noexcept {
  (void)conn;
  (void)fin;
  (void)stream_user_data;

  auto* session = static_cast<H3Session*>(conn_user_data);

  auto it = session->pending_headers_.find(stream_id);
  if (it == session->pending_headers_.end()) {
    return 0;
  }

  const auto& headers = it->second;

  // WebTransport CONNECT リクエストかチェック
  bool is_connect = false;
  bool is_webtransport = false;
  std::string status;

  for (const auto& header : headers) {
    if (header.first == ":method" && header.second == "CONNECT") {
      is_connect = true;
    }
    if (header.first == ":protocol") {
      if (header.second == "webtransport-h3" ||
          header.second == "webtransport") {
        // "webtransport-h3" はネイティブ HTTP/3 セッションのトークン
        // (draft-ietf-webtrans-http3-16 Section 3.2)。
        // "webtransport" は現行仕様ではカプセルベースプロトコル用トークン
        // (draft-17 Section 2.1.2) であるが、実ブラウザ (Chromium /
        // WebKit) および Shiguredo WebTransport DevTools は現時点でも
        // ":protocol: webtransport" で CONNECT する (実測済み)。
        // draft-17 は「unknown の :protocol を受信した場合は 501 を返す
        // SHOULD (RFC 9220 Section 3)」を定めるが、実ブラウザ互換を優先して
        // 本実装は "webtransport" もネイティブセッションとして受理する
        // (将来の仕様改訂でトークンが統一された場合に削除する)。
        // カプセルベースプロトコルのトークンとネイティブセッションの混同は
        // ストリーム先頭シグナルの意味が異なり得る (draft-17 Section 2.1.2)
        // ため、カプセルベースプロトコルを実装するまで本実装の判定は
        // "webtransport" を含む。これは仕様との既知の逸脱である
        is_webtransport = true;
      }
    }
    if (header.first == ":status") {
      status = header.second;
    }
  }

  if (is_connect && is_webtransport && session->is_server_) {
    // Origin 検証に失敗した場合は 403 で拒否する
    if (!session->verify_origin(headers)) {
      session->reject_session(stream_id, 403);
      // QPACK デコードブロック中に fin を検知した保留ストリームは、CONNECT
      // 判定されなかったため記録を除去する (receive_stream_data の移行処理
      // は session_ids_ への挿入を条件とするため、このストリームは移行され
      // ない)
      session->pending_qpack_blocked_fin_stream_ids_.erase(stream_id);
      session->pending_headers_.erase(it);
      return 0;
    }

    // サーバー: WebTransport セッションリクエストを受信
    session->session_ids_.insert(stream_id);

    H3Event event;
    event.type = H3EventType::SessionReady;
    event.session_id = stream_id;
    // アプリが on_session_request で CONNECT ヘッダー (Origin 等) を検証して
    // 拒否できるように、受信ヘッダーを載せる
    event.headers = headers;
    session->push_event(std::move(event));
  } else if (!session->is_server_ && !status.empty()) {
    // クライアント: WebTransport セッション応答の処理。
    // 2xx 応答の受信でセッションが確立される (draft-ietf-webtrans-http3-16
    // Section 3.2 の「クライアントの視点では、2xx 応答を受信したときに
    // セッションが確立される」)。nghttp3 は 2xx 全般をセッション確立として
    // 扱う (status_code / 100 == 2 による confirm。201 等の 2xx 非 200
    // 応答でもセッションが確定する) ため、誤って削除しない。
    // SESSION_READY は 2xx 全般で発火する (高レベル Client.connect が
    // SESSION_READY を待つため。200 のみだった場合、201 等の 2xx 非 200
    // 応答で connect がハングした)
    if (status[0] == '1') {
      // 1xx 中間応答は最終応答ではない (RFC 9110 Section 15.2)。nghttp3 は
      // 1xx を受信すると status_code を -1 に戻して最終応答を待つため
      // (http_on_response_headers)、セッションの確立・拒否の判定をここでは
      // 行わない。最終応答 (2xx または非 2xx) の受信で改めて判定する
    } else if (status[0] != '2') {
      // 非 2xx 応答 (拒否・リダイレクト) ではセッションは確立されなかった
      // (draft-ietf-webtrans-http3-16 Section 3.2 では 2xx のみが確立)。
      // 楽観的送信 (Section 4) は応答受信までの許容であり、拒否後の送信は
      // 塞がなければならない。nghttp3 は非 2xx 応答を受信した CONNECT
      // ストリームを reset する (abort_stream。status_code / 100 == 2 が
      // 成立しないため) ため end_stream コールバックが発火せず、既存の
      // FIN 経路では session_ids_ から削除されない。ここで session_ids_
      // から削除して、拒否されたセッション ID 宛の send_datagram /
      // open_stream を塞ぐ。SessionClosed は発火しない (一度も確立されて
      // いないセッションの終了通知という意味論が合わないため、黙って
      // 削除する)。
      // 拒否の通知は SessionRejected イベント (status_code 付き。h2 側の
      // SessionRejected と同じ構造) として push し、高レベル
      // Client.connect が False を返す根拠にする
      session->session_ids_.erase(stream_id);
      session->accepted_session_ids_.erase(stream_id);
      session->forget_pre_accept_session(stream_id);
      H3Event rejected_event;
      rejected_event.type = H3EventType::SessionRejected;
      rejected_event.session_id = stream_id;
      uint32_t code = 0;
      const auto parse_result =
          std::from_chars(status.data(), status.data() + status.size(), code);
      if (parse_result.ec != std::errc{} || code < 100 || code >= 600) {
        code = 0;
      }
      rejected_event.status_code = code;
      session->push_event(std::move(rejected_event));
    } else if (session->session_ids_.count(stream_id) > 0) {
      // 受理確定を記録し、受理前バッファの計数を終了する
      session->accepted_session_ids_.insert(stream_id);
      session->forget_pre_accept_session(stream_id);
      H3Event event;
      event.type = H3EventType::SessionReady;
      event.session_id = stream_id;
      session->push_event(std::move(event));
    }
  }

  // CONNECT 判定されなかったサーバー側ストリーム (通常の HTTP リクエスト等)
  // の QPACK ブロック中 fin 記録を除去し、非 WebTransport リクエストには
  // 405 (Allow: CONNECT) を返してストリームを終端する。CONNECT 判定された
  // ストリームの記録は receive_stream_data の後段で
  // pending_pre_accept_fin_session_ids_ へ移行されるため、ここでは除去しない
  if (session->is_server_ && !(is_connect && is_webtransport)) {
    session->pending_qpack_blocked_fin_stream_ids_.erase(stream_id);
    // WebTransport エンドポイントとして、非 WebTransport リクエストには
    // 405 (Allow: CONNECT) を返してストリームを終端する。
    // draft-ietf-webtrans-http3-16 Section 3.2 の 405 SHOULD は
    // extended CONNECT + :protocol=webtransport-h3 が対象だが、通常の
    // HTTP リクエストへの 405 は WebTransport 専用エンドポイントとしての
    // 実装ポリシーである (h2 の非 WebTransport リクエストへの 405 と同じ)。
    // 未対応 :protocol の extended CONNECT には RFC 9220 Section 3 の 501
    // SHOULD があるが、同じく 405 を返す方針とする (:authority のみの
    // 古典 CONNECT もここに到達する)
    session->reject_session(stream_id, 405);
  }

  session->pending_headers_.erase(it);
  return 0;
}

int H3Session::end_stream_cb(nghttp3_conn* conn,
                             int64_t stream_id,
                             void* conn_user_data,
                             void* stream_user_data) noexcept {
  (void)conn;
  (void)stream_user_data;

  auto* session = static_cast<H3Session*>(conn_user_data);

  // 受信側のストリームが FIN で閉じられたときに呼ばれる。CONNECT ストリーム
  // (クライアント起動双方向ストリーム) の FIN はセッション終了の正当な経路
  // であり (draft-ietf-webtrans-http3-16 Section 6 のセッション終了条件の
  // 1 つ目)、セッション終了の検知が必要。CONNECT ストリームの判定は
  // session_ids_ のメンバーシップで行う (データストリームは stream_info_ に
  // 登録されるだけで session_ids_ には含まれないため誤検知しない)。
  // このコールバックは nghttp3_conn_read_stream2 の処理中に同期発火するため、
  // ここで nghttp3 を再度呼ぶと再入による状態破壊の恐れがある。セッション ID
  // を保留集合に記録するだけに留め、後始末は receive_stream_data が
  // nghttp3_conn_read_stream2 から戻った後に close_stream で行う
  if (session->session_ids_.count(stream_id) > 0) {
    session->pending_fin_session_ids_.insert(stream_id);
  }
  return 0;
}

int H3Session::stop_sending_cb(nghttp3_conn* conn,
                               int64_t stream_id,
                               uint64_t app_error_code,
                               void* conn_user_data,
                               void* stream_user_data) noexcept {
  (void)conn;
  (void)stream_user_data;

  // nghttp3 が QUIC STOP_SENDING の送出を要求している
  auto* session = static_cast<H3Session*>(conn_user_data);

  // セッション終了を引き起こした CONNECT ストリーム自身への停止要求は
  // イベント化しない (理由は reset_stream_cb と同じ)
  if (session->processing_ctrl_fin_stream_id_ == stream_id) {
    return 0;
  }

  H3Event event;
  event.type = H3EventType::StopSending;
  event.stream_id = stream_id;
  event.error_code = app_error_code;

  auto it = session->stream_info_.find(stream_id);
  if (it != session->stream_info_.end()) {
    event.session_id = it->second.session_id;
  } else if (session->session_ids_.count(stream_id) > 0) {
    // CONNECT ストリーム自身への停止要求。セッション ID は CONNECT
    // ストリーム ID そのもの (draft-ietf-webtrans-http3-17 Section 2.2)
    event.session_id = stream_id;
  }

  session->push_event(std::move(event));
  return 0;
}

int H3Session::reset_stream_cb(nghttp3_conn* conn,
                               int64_t stream_id,
                               uint64_t app_error_code,
                               void* conn_user_data,
                               void* stream_user_data) noexcept {
  (void)conn;
  (void)stream_user_data;

  // nghttp3 が QUIC RESET_STREAM の送出を要求している
  auto* session = static_cast<H3Session*>(conn_user_data);

  // セッション終了を引き起こした CONNECT ストリーム自身へのリセット要求は
  // イベント化しない。終了は SessionClosed で通知し、高レベル層が CONNECT
  // ストリームを FIN で閉じる
  if (session->processing_ctrl_fin_stream_id_ == stream_id) {
    return 0;
  }

  // nghttp3 が不正な WT_CLOSE_SESSION カプセルを検知すると、WT セッションを
  // CLOSED にして CONNECT ストリームを H3_MESSAGE_ERROR で abort する
  // (nghttp3 1.20.0 以降は read_stream2 が正値を返すため負値分岐では検知
  // できない)。コールバック内で nghttp3 を呼べないため記録だけ行い、
  // read_stream2 または confirm から戻った後に
  // process_pending_wt_message_error_sessions で後始末する
  if (session->session_ids_.count(stream_id) > 0 &&
      app_error_code == kH3MessageError) {
    session->pending_wt_message_error_session_ids_.insert(stream_id);
  }

  H3Event event;
  event.type = H3EventType::ResetStream;
  event.stream_id = stream_id;
  event.error_code = app_error_code;

  auto it = session->stream_info_.find(stream_id);
  if (it != session->stream_info_.end()) {
    event.session_id = it->second.session_id;
  } else if (session->session_ids_.count(stream_id) > 0) {
    // CONNECT ストリーム自身へのリセット要求。セッション ID は CONNECT
    // ストリーム ID そのもの (draft-ietf-webtrans-http3-17 Section 2.2)
    event.session_id = stream_id;
  }

  session->push_event(std::move(event));
  return 0;
}

int H3Session::shutdown_cb(nghttp3_conn* conn,
                           int64_t id,
                           void* conn_user_data) noexcept {
  (void)conn;

  // GOAWAY 受信は graceful shutdown の通知であり接続エラーではない
  // (draft-ietf-webtrans-http3-16 Section 4.7: GOAWAY 受信後もセッションを
  // 継続してよい)。closed_ は立てず (is_closed() は接続エラーのみを表す)、
  // GOAWAY ID 付きのイベントを積んでアプリに通知する
  auto* session = static_cast<H3Session*>(conn_user_data);
  H3Event event;
  event.type = H3EventType::GoAway;
  event.goaway_id = static_cast<uint64_t>(id);
  session->push_event(std::move(event));
  return 0;
}

int H3Session::recv_settings2_cb(nghttp3_conn* conn,
                                 const nghttp3_proto_settings* settings,
                                 void* conn_user_data) noexcept {
  (void)conn;

  auto* session = static_cast<H3Session*>(conn_user_data);
  if (settings == nullptr) {
    return 0;
  }

  // draft-17 Section 3.1: 対向の SETTINGS を記録し、
  // is_webtransport_ready() が WebTransport 対応を判定できるようにする
  session->settings_received_ = true;
  session->peer_wt_enabled_ = settings->wt_enabled == 1;
  session->peer_enable_connect_protocol_ =
      settings->enable_connect_protocol == 1;
  session->peer_h3_datagram_ = settings->h3_datagram == 1;
  return 0;
}

int H3Session::recv_wt_data_cb(nghttp3_conn* conn,
                               int64_t session_id,
                               int64_t stream_id,
                               const uint8_t* data,
                               size_t datalen,
                               void* conn_user_data,
                               void* stream_user_data) noexcept {
  (void)conn;
  (void)stream_user_data;

  auto* session = static_cast<H3Session*>(conn_user_data);

  // 終了したセッション ID 宛のデータストリーム (ghost ストリーム) は
  // アプリに配信しない。close_session (WT_CLOSE_SESSION 送出) と
  // recv_wt_close_session_cb (WT_CLOSE_SESSION 受信) は session_ids_ から
  // セッション ID を削除するが、nghttp3 の CONNECT ストリームはストリーム
  // テーブルに残存するため、セッション終了後にピアが開いたデータストリーム
  // は nghttp3 が受容してこのコールバックが呼ばれる。受理前 FIN を検知した
  // セッション (終了を学習済みだが close_stream による後始末前) も同様に
  // 配信しない。ここでセッションの終了状態 (session_ids_ に含まれない・
  // 受理前 FIN 検知済み) を確認し、終了したセッションの場合は StreamData
  // イベントを発火せず、stream_info_ への登録もスキップして破棄する。
  // 受理前 (accept_session 前) のデータは nghttp3 が WT_SESSION_BLOCKED
  // でバッファリングするため recv_wt_data_cb は呼ばれず、pending 集合の
  // チェックは防御的であり、実効的な判定は受理後 (accepted 集合) で
  // 行われる。根拠は draft-ietf-webtrans-http3-16 Section 6 の MUST
  // (終了を学習したエンドポイントは属するストリームの受信側の読み取りを
  // 中止する) と Section 4 の「closed session 宛のデータの扱いは Section 6
  // に従う」。本修正はアプリ配信の抑止のみであり、トランスポート側の
  // 読み取り中止 (STOP_SENDING / RESET_STREAM 送出) は実装しない
  // (スコープ外)。コールバック内で nghttp3 を再呼び出ししない (再入防止)
  // ため、トランスポート側の後始末 (close_stream) は行わない。破棄した
  // ghost ストリームはピアの FIN / RESET まで nghttp3 のストリームテーブル
  // に残存する (既知の制約)
  if (session->session_ids_.count(session_id) == 0 ||
      session->pending_pre_accept_fin_session_ids_.count(session_id) > 0 ||
      session->pre_accept_fin_accepted_session_ids_.count(session_id) > 0) {
    return 0;
  }

  // 受信したストリームを stream_info_ に登録 (まだ登録されていない場合)
  // 書き込み登録はまだなので is_write_registered = false
  if (session->stream_info_.find(stream_id) == session->stream_info_.end()) {
    StreamInfo info;
    info.stream_id = stream_id;
    info.session_id = session_id;
    info.is_unidirectional = (stream_id & 0x2) != 0;
    info.is_incoming = true;
    info.is_write_registered = false;
    session->stream_info_[stream_id] = info;
  }

  H3Event event;
  event.type = H3EventType::StreamData;
  event.session_id = session_id;
  event.stream_id = stream_id;
  event.data = std::vector<uint8_t>(data, data + datalen);
  session->push_event(std::move(event));

  return 0;
}

int H3Session::recv_wt_close_session_cb(nghttp3_conn* conn,
                                        int64_t session_id,
                                        uint32_t wt_error_code,
                                        const uint8_t* msg,
                                        size_t msglen,
                                        void* conn_user_data,
                                        void* stream_user_data) noexcept {
  (void)conn;
  (void)stream_user_data;

  auto* session = static_cast<H3Session*>(conn_user_data);

  // Application Error Message の不正検知 (draft-17 Section 6 の MUST:
  // 「If the Application Error Message exceeds 1024 bytes or is not valid
  // UTF-8, the receiver MUST reset the stream with code H3_MESSAGE_ERROR」)。
  // 1024 バイト超過 (および 4 バイト未満の不正な長さ) は nghttp3 が LENGTH
  // 段階で NGHTTP3_ERR_WT_MESSAGE_ERROR (以前の nghttp3 は
  // NGHTTP3_ERR_H3_MESSAGE_ERROR) を返すため、本コールバックが発火する前に
  // 弾かれる (ここに到達するのは不正 UTF-8 のみ。msglen > 1024 は nghttp3 の
  // 実装変更で到達し得る防御的チェック)。検知した場合はコールバック内で
  // nghttp3 を呼べない
  // (再入防止) ため、セッション ID の保留と非 0 の戻りだけを行う。
  // 非 0 を返すと nghttp3 は NGHTTP3_ERR_CALLBACK_FAILURE を返し、nghttp3 の
  // デフォルトのセッションシャットダウン (WT_SESSION_GONE = 0x170D7B68 での
  // リセット) を止める。0 を返すと 0x170D7B68 が先行し、リセットコードを
  // H3_MESSAGE_ERROR (0x010E) にできないため、この経路が仕様 MUST を満たす
  // 唯一の方法である。読み取りが CALLBACK_FAILURE で戻った先
  // (receive_stream_data の負値分岐 / accept_session の確認失敗分岐) で
  // handle_wt_close_session_error を実行する
  if (msglen > kMaxApplicationErrorMessageBytes ||
      (msglen > 0 && !bindings::is_valid_utf8(msg, msglen))) {
    session->pending_wt_close_session_error_session_id_ = session_id;
    return NGHTTP3_ERR_H3_MESSAGE_ERROR;
  }

  // 当該セッションに属するストリーム情報と送信バッファを削除する
  session->erase_session_streams(session_id);
  session->session_ids_.erase(session_id);
  session->accepted_session_ids_.erase(session_id);
  session->forget_pre_accept_session(session_id);

  // 遅延クローズ保留中 (受理済みで 2xx レスポンスが発生し得る) のセッション
  // は、未送信の 2xx を破棄するため close_stream を実行する必要がある。
  // recv_wt_close_session_cb は nghttp3_conn_read_stream2 の処理中に同期
  // 発火するため、コールバック内で nghttp3 を呼ぶと再入になる。セッション
  // ID を保留集合に記録し、receive_stream_data が nghttp3_conn_read_stream2
  // から戻った後に破棄する (詳細は discard_stale_2xx の実装コメント。
  // accept_session の confirm 処理中に発火した場合は accept_session 内で
  // 破棄する)。
  // 破棄記録の条件は次のいずれかとする:
  // - pre_accept_fin_accepted_session_ids_ に含まれる (遅延クローズ保留中。
  //   WT_CLOSE_SESSION 受信時に 2xx が未送信のため破棄対象になる)
  // - accept_session の confirm 処理中に発火した (accepting_session_id_ と
  //   一致する)。受理前にバッファされた WT_CLOSE_SESSION カプセルが confirm
  //   の処理中 (process_blocked_wt_stream_data) に同期処理される経路であり、
  //   2xx は submit 済みのため破棄対象になる。受理前 FIN がカプセルより先
  //   に届いていない (FIN 検知前に accept_session が実行される) 場合は移行
  //   処理が成立しないため、この条件が無いと破棄されない。confirm が失敗
  //   する場合は process_blocked_wt_stream_data が呼ばれず本コールバックも
  //   発火しない (万一発火済みで confirm が失敗した場合も、accept_session
  //   の失敗分岐で記録済みエントリが処理される。close_stream の CONNECT
  //   ストリーム判定は session_ids_ のメンバーシップに依存するため、
  //   SessionClosed は発火しない)
  // 未受理 (検知のみ。pending_pre_accept_fin_session_ids_ に含まれる) の
  // セッションは 2xx が未発生のため破棄対象がなく、対象外とする (同集合の
  // エントリは既存どおり残る)
  if (session->pre_accept_fin_accepted_session_ids_.count(session_id) > 0 ||
      session->accepting_session_id_ == session_id) {
    session->pending_stale_2xx_discard_session_ids_.insert(session_id);
  }

  H3Event event;
  event.type = H3EventType::SessionClosed;
  event.session_id = session_id;
  event.error_code = wt_error_code;
  if (msg != nullptr && msglen > 0) {
    event.error_message =
        std::string(reinterpret_cast<const char*>(msg), msglen);
  }
  session->push_event(std::move(event));

  return 0;
}

// ========== Python バインディング ==========

void bind_webtransport_h3(nb::module_& m) {
  auto h3_mod = m.def_submodule("h3", "WebTransport over HTTP/3");

  // H3SessionConfig のバインディング
  nb::class_<H3SessionConfig>(h3_mod, "Config", "WebTransport over HTTP/3 設定")
      .def(nb::init<>(), nb::sig("def __init__(self) -> None"))
      .def_rw("max_field_section_size",
              &H3SessionConfig::max_field_section_size)
      .def_rw("qpack_max_dtable_capacity",
              &H3SessionConfig::qpack_max_dtable_capacity)
      .def_rw("qpack_blocked_streams", &H3SessionConfig::qpack_blocked_streams)
      .def_rw("wt_pre_accept_buffer_limit",
              &H3SessionConfig::wt_pre_accept_buffer_limit,
              "受理前 WebTransport データストリーム 1 本あたりの累計受信バイト"
              "上限 (0 で即時拒否。超過時は WT_BUFFERED_STREAM_REJECTED で"
              "拒否)")
      .def_rw("is_server", &H3SessionConfig::is_server)
      .def_rw("allowed_origins", &H3SessionConfig::allowed_origins,
              "許可オリジンリスト (空なら全オリジンを受理)");

  // H3EventType のバインディング
  nb::enum_<H3EventType>(h3_mod, "EventType", "WebTransport イベント種別")
      .value("SESSION_READY", H3EventType::SessionReady)
      .value("SESSION_CLOSED", H3EventType::SessionClosed)
      .value("STREAM_DATA", H3EventType::StreamData)
      .value("STREAM_CLOSED", H3EventType::StreamClosed)
      .value("RESET_STREAM", H3EventType::ResetStream)
      .value("STOP_SENDING", H3EventType::StopSending)
      .value("DATAGRAM", H3EventType::Datagram)
      .value("ERROR", H3EventType::Error)
      .value("SESSION_REJECTED", H3EventType::SessionRejected)
      .value("GOAWAY", H3EventType::GoAway);

  // H3Event のバインディング
  nb::class_<H3Event>(h3_mod, "Event", "WebTransport イベント")
      .def(nb::init<>(), nb::sig("def __init__(self) -> None"))
      .def_ro("type", &H3Event::type)
      .def_ro("session_id", &H3Event::session_id)
      .def_ro("stream_id", &H3Event::stream_id)
      .def_prop_ro(
          "data",
          [](const H3Event& e) {
            return nb::bytes(reinterpret_cast<const char*>(e.data.data()),
                             e.data.size());
          },
          "イベントデータ")
      .def_ro("error_code", &H3Event::error_code)
      .def_ro("error_message", &H3Event::error_message)
      .def_ro("status_code", &H3Event::status_code,
              "SessionRejected 発火時の HTTP status code。他イベントでは 0 "
              "(パース失敗・範囲外は 0 に丸められる)")
      .def_ro(
          "goaway_id", &H3Event::goaway_id,
          "GoAway 発火時の GOAWAY ID。他イベントでは 0 (RFC 9114 Section "
          "7.2.6: "
          "クライアント→サーバー方向は push ID、サーバー→クライアント方向は "
          "クライアントが開始した要求の ID)")
      .def_ro("headers", &H3Event::headers,
              "SESSION_READY 発火時の受信 CONNECT ヘッダー。他イベントでは空");

  // StreamInfo のバインディング
  nb::class_<StreamInfo>(h3_mod, "StreamInfo", "WebTransport ストリーム情報")
      .def(nb::init<>(), nb::sig("def __init__(self) -> None"))
      .def_ro("stream_id", &StreamInfo::stream_id)
      .def_ro("session_id", &StreamInfo::session_id)
      .def_ro("is_unidirectional", &StreamInfo::is_unidirectional)
      .def_ro("is_incoming", &StreamInfo::is_incoming)
      .def_ro("is_write_registered", &StreamInfo::is_write_registered);

  // H3Session のバインディング
  nb::class_<H3Session>(h3_mod, "Session",
                        "WebTransport over HTTP/3 セッション")
      .def_static(
          "create_client",
          [](const H3SessionConfig& config) {
            auto session = H3Session::create_client(config);
            if (!session) {
              throw std::runtime_error(
                  "Failed to create WebTransport H3 client session");
            }
            return session.release();
          },
          nb::arg("config"), nb::rv_policy::take_ownership,
          nb::sig("def create_client(config: Config) -> Session"),
          "クライアントセッションを作成")
      .def_static(
          "create_server",
          [](const H3SessionConfig& config) {
            auto session = H3Session::create_server(config);
            if (!session) {
              throw std::runtime_error(
                  "Failed to create WebTransport H3 server session");
            }
            return session.release();
          },
          nb::arg("config"), nb::rv_policy::take_ownership,
          nb::sig("def create_server(config: Config) -> Session"),
          "サーバーセッションを作成")
      .def(
          "receive_stream_data",
          [](H3Session& s, int64_t stream_id, nb::bytes data, bool fin) {
            bindings::check_python_input_size("receive_stream_data data",
                                              data.size());
            return s.receive_stream_data(
                stream_id,
                std::vector<uint8_t>(data.c_str(), data.c_str() + data.size()),
                fin);
          },
          nb::lock_self(), nb::arg("stream_id"), nb::arg("data"),
          nb::arg("fin") = false,
          nb::sig("def receive_stream_data(self, stream_id: int, data: "
                  "bytes, fin: bool = False) -> int"),
          "QUIC ストリームからデータを受信 (data が 1 MiB 超の場合は "
          "ValueError)")
      .def(
          "receive_datagram",
          [](H3Session& s, nb::bytes data) {
            bindings::check_python_input_size("receive_datagram data",
                                              data.size());
            s.receive_datagram(
                std::vector<uint8_t>(data.c_str(), data.c_str() + data.size()));
          },
          nb::lock_self(), nb::arg("data"),
          nb::sig("def receive_datagram(self, data: bytes) -> None"),
          "QUIC データグラムを受信 (data が 1 MiB 超の場合は ValueError)")
      .def(
          "get_streams_to_send",
          [](H3Session& s) {
            auto streams = s.get_streams_to_send();
            std::vector<std::tuple<int64_t, nb::bytes, bool>> result;
            result.reserve(streams.size());
            for (auto& [stream_id, data, fin] : streams) {
              result.emplace_back(
                  stream_id,
                  nb::bytes(reinterpret_cast<const char*>(data.data()),
                            data.size()),
                  fin);
            }
            return result;
          },
          nb::lock_self(),
          nb::sig("def get_streams_to_send(self) -> list[tuple[int, "
                  "bytes, bool]]"),
          "送信すべきストリームデータを取得")
      .def(
          "get_datagrams_to_send",
          [](H3Session& s) {
            auto datagrams = s.get_datagrams_to_send();
            std::vector<nb::bytes> result;
            result.reserve(datagrams.size());
            for (auto& data : datagrams) {
              result.emplace_back(nb::bytes(
                  reinterpret_cast<const char*>(data.data()), data.size()));
            }
            return result;
          },
          nb::lock_self(),
          nb::sig("def get_datagrams_to_send(self) -> list[bytes]"),
          "送信すべきデータグラムを取得")
      .def("bind_control_stream", &H3Session::bind_control_stream,
           nb::lock_self(), nb::arg("stream_id"),
           nb::sig("def bind_control_stream(self, stream_id: int) -> None"),
           "コントロールストリーム ID を設定")
      .def("bind_qpack_encoder_stream", &H3Session::bind_qpack_encoder_stream,
           nb::lock_self(), nb::arg("stream_id"),
           nb::sig(
               "def bind_qpack_encoder_stream(self, stream_id: int) -> None"),
           "QPACK エンコーダーストリーム ID を設定")
      .def("bind_qpack_decoder_stream", &H3Session::bind_qpack_decoder_stream,
           nb::lock_self(), nb::arg("stream_id"),
           nb::sig(
               "def bind_qpack_decoder_stream(self, stream_id: int) -> None"),
           "QPACK デコーダーストリーム ID を設定")
      .def("connect", &H3Session::connect, nb::lock_self(),
           nb::arg("stream_id"), nb::arg("url"), nb::arg("origin") = "",
           nb::sig("def connect(self, stream_id: int, url: str, "
                   "origin: str = '') -> bool"),
           "WebTransport セッションを開始 (クライアント用)")
      .def("accept_session", &H3Session::accept_session, nb::lock_self(),
           nb::arg("stream_id"),
           nb::sig("def accept_session(self, stream_id: int) -> bool"),
           "WebTransport セッションを受理 (サーバー用)")
      .def("reject_session", &H3Session::reject_session, nb::lock_self(),
           nb::arg("stream_id"), nb::arg("status_code"),
           nb::sig("def reject_session(self, stream_id: int, status_code: int) "
                   "-> None"),
           "WebTransport セッションを拒否 (サーバー用。405 の場合は "
           "Allow: CONNECT を応答に含める。非 WebTransport リクエストへの "
           "405 応答にも使う)")
      .def("open_stream", &H3Session::open_stream, nb::lock_self(),
           nb::arg("session_id"), nb::arg("stream_id"),
           nb::arg("is_unidirectional"),
           nb::sig("def open_stream(self, session_id: int, stream_id: int, "
                   "is_unidirectional: bool) -> bool"),
           "WebTransport ストリームを開く")
      .def(
          "send_stream_data",
          [](H3Session& s, int64_t stream_id, nb::bytes data, bool fin) {
            bindings::check_python_input_size("send_stream_data data",
                                              data.size());
            s.send_stream_data(
                stream_id,
                std::vector<uint8_t>(data.c_str(), data.c_str() + data.size()),
                fin);
          },
          nb::lock_self(), nb::arg("stream_id"), nb::arg("data"),
          nb::arg("fin") = false,
          nb::sig("def send_stream_data(self, stream_id: int, data: "
                  "bytes, fin: bool = False) -> None"),
          "WebTransport ストリームにデータを送信 (data が 1 MiB 超の場合は "
          "ValueError)")
      .def(
          "send_datagram",
          [](H3Session& s, int64_t session_id, nb::bytes data) {
            bindings::check_python_input_size("send_datagram data",
                                              data.size());
            s.send_datagram(
                session_id,
                std::vector<uint8_t>(data.c_str(), data.c_str() + data.size()));
          },
          nb::lock_self(), nb::arg("session_id"), nb::arg("data"),
          nb::sig("def send_datagram(self, session_id: int, data: bytes) "
                  "-> None"),
          "WebTransport データグラムを送信 (data が 1 MiB 超の場合は "
          "ValueError)")
      .def("close_stream", &H3Session::close_stream, nb::lock_self(),
           nb::arg("stream_id"), nb::arg("error_code") = 0,
           nb::sig("def close_stream(self, stream_id: int, error_code: int = "
                   "0) -> int"),
           "WebTransport ストリームを閉じる (nghttp3 に通知)。戻り値は"
           "リセットされたストリームが属するセッション ID。復元できない"
           "場合は -1")
      .def("reset_stream", &H3Session::reset_stream, nb::lock_self(),
           nb::arg("stream_id"), nb::arg("error_code") = 0,
           nb::sig("def reset_stream(self, stream_id: int, error_code: int = "
                   "0) -> None"),
           "WebTransport ストリームをリセットする (nghttp3 に通知。"
           "データストリームは WT_APPLICATION_ERROR へリマップ)")
      .def("map_send_error_code", &H3Session::map_send_error_code,
           nb::lock_self(), nb::arg("stream_id"), nb::arg("error_code"),
           nb::sig("def map_send_error_code(self, stream_id: int, "
                   "error_code: int) -> int"),
           "送信時のエラーコードをワイヤ用に変換する "
           "(データストリームは WT_APPLICATION_ERROR へリマップ)")
      .def("shutdown_stream_write", &H3Session::shutdown_stream_write,
           nb::lock_self(), nb::arg("stream_id"),
           nb::sig("def shutdown_stream_write(self, stream_id: int) -> None"),
           "ストリームの書き込み側をシャットダウンする (以後の "
           "send_stream_data は no-op。受信方向は生存したまま)")
      .def("close_session", &H3Session::close_session, nb::lock_self(),
           nb::arg("session_id"), nb::arg("error_code") = 0,
           nb::arg("error_message") = "",
           nb::sig("def close_session(self, session_id: int, error_code: int = "
                   "0, error_message: str = '') -> None"),
           "WebTransport セッションを閉じる")
      .def("next_event", &H3Session::next_event, nb::lock_self(),
           nb::sig("def next_event(self) -> Event | None"),
           "次のイベントを取得")
      .def("get_required_streams", &H3Session::get_required_streams,
           nb::lock_self(),
           nb::sig("def get_required_streams(self) -> list[tuple[str, bool]]"),
           "必要な QUIC ストリーム ID のリストを取得")
      .def("is_closed", &H3Session::is_closed, nb::lock_self(),
           nb::sig("def is_closed(self) -> bool"),
           "接続が閉じられたか (接続エラーを意味する nghttp3 の負値 return "
           "のときのみ "
           "真。GOAWAY 受信では真にならず、セッションを継続できる)")
      .def(
          "is_webtransport_ready", &H3Session::is_webtransport_ready,
          nb::lock_self(), nb::sig("def is_webtransport_ready(self) -> bool"),
          "対向 SETTINGS で WebTransport over HTTP/3 が有効か (クライアント用)")
      .def("get_session_ids", &H3Session::get_session_ids, nb::lock_self(),
           nb::sig("def get_session_ids(self) -> list[int]"),
           "確立されたセッション ID のリストを取得")
      .def("get_session_streams", &H3Session::get_session_streams,
           nb::lock_self(), nb::arg("session_id"),
           nb::sig("def get_session_streams(self, session_id: int) -> "
                   "list[StreamInfo]"),
           "セッションに属するストリームを取得")
      .def("set_max_client_streams_bidi",
           &H3Session::set_max_client_streams_bidi, nb::lock_self(),
           nb::arg("max_streams"),
           nb::sig("def set_max_client_streams_bidi(self, max_streams: int) -> "
                   "None"),
           "クライアントからの双方向ストリームの最大数を設定 "
           "(単調増加のみ。減少値は ValueError)")
      .def("_has_stream_buffer", &H3Session::has_stream_buffer, nb::lock_self(),
           nb::arg("stream_id"),
           nb::sig("def _has_stream_buffer(self, stream_id: int) -> "
                   "bool | None"),
           "テスト専用: ストリームの送信バッファエントリの有無を確認")
      .def("_has_pending_qpack_blocked_fin_stream",
           &H3Session::has_pending_qpack_blocked_fin_stream, nb::lock_self(),
           nb::arg("stream_id"),
           nb::sig("def _has_pending_qpack_blocked_fin_stream(self, "
                   "stream_id: int) -> bool | None"),
           "テスト専用: QPACK ブロック中 fin の保留記録の有無を確認")
      .def("_has_pending_headers", &H3Session::has_pending_headers,
           nb::lock_self(), nb::arg("stream_id"),
           nb::sig("def _has_pending_headers(self, stream_id: int) -> "
                   "bool | None"),
           "テスト専用: 受信途中のヘッダーブロックのエントリの有無を確認")
      .def("stream_writable", &H3Session::stream_writable, nb::lock_self(),
           nb::arg("stream_id"),
           nb::sig("def stream_writable(self, stream_id: int) -> int | None"),
           "ストリームが書き込み可能か確認")
      .def("stream_flushed", &H3Session::stream_flushed, nb::lock_self(),
           nb::arg("stream_id"),
           nb::sig("def stream_flushed(self, stream_id: int) -> int | None"),
           "ストリームの全送信データが QUIC スタックに受け渡し済みか確認")
      .def("stream_wt_session_id", &H3Session::stream_wt_session_id,
           nb::lock_self(), nb::arg("stream_id"),
           nb::sig("def stream_wt_session_id(self, stream_id: int) -> "
                   "int | None"),
           "ストリームが属する WebTransport セッション ID を取得")
      .def("block_stream", &H3Session::block_stream, nb::lock_self(),
           nb::arg("stream_id"),
           nb::sig("def block_stream(self, stream_id: int) -> None"),
           "ストリームの QUIC フロー制御ブロックを通知")
      .def("unblock_stream", &H3Session::unblock_stream, nb::lock_self(),
           nb::arg("stream_id"),
           nb::sig("def unblock_stream(self, stream_id: int) -> bool"),
           "ストリームの QUIC フロー制御ブロック解除を通知")
      .def("max_concurrent_streams", &H3Session::max_concurrent_streams,
           nb::lock_self(), nb::arg("n"),
           nb::sig("def max_concurrent_streams(self, n: int) -> None"),
           "同時ストリーム数のヒントを設定");
}

}  // namespace h3
}  // namespace webtransport
