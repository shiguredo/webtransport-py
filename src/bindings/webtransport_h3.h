/**
 * WebTransport over HTTP/3 バインディング
 *
 * Sans-IO スタイルの WebTransport over HTTP/3 実装
 * HTTP/3 セッション上で WebTransport セッションを管理
 */

#pragma once

#include <nanobind/nanobind.h>
#include <nanobind/stl/function.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/pair.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/tuple.h>
#include <nanobind/stl/vector.h>

#include <nghttp3/nghttp3.h>

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace nb = nanobind;

namespace webtransport {
namespace h3 {

/**
 * WebTransport セッション設定
 */
struct H3SessionConfig {
  // 最大フィールドセクションサイズ
  uint64_t max_field_section_size = 65536;

  // QPACK 設定
  uint64_t qpack_max_dtable_capacity = 4096;
  uint64_t qpack_blocked_streams = 100;

  // サーバーモードかどうか
  bool is_server = false;

  // 許可オリジン (サーバー用。空なら全オリジンを受理する)
  std::vector<std::string> allowed_origins;

  // 受理前 (セッション確定前) の WebTransport データストリーム 1 本あたりの
  // 累計受信バイト上限。超過時は WT_BUFFERED_STREAM_REJECTED で拒否する
  // (draft-ietf-webtrans-http3-16 Section 4.6 の MUST: 受理前バッファの上限)。
  // h2 の同名設定はセッション単位のカプセルバッファ上限であり、本設定は
  // ストリーム単位で意味が異なる。総量は QUIC の同時ストリーム数上限
  // (quic.Config の max_streams_bidi / max_streams_uni) で有界になる。
  // 0 を設定した場合は受理前データを 1 バイトでも受信した時点で拒否する
  uint64_t wt_pre_accept_buffer_limit = 65536;
};

/**
 * WebTransport イベント種別
 */
enum class H3EventType {
  // セッション関連
  SessionReady,
  SessionClosed,

  // ストリーム関連
  StreamData,
  StreamClosed,

  // nghttp3 が QUIC 層に RESET_STREAM / STOP_SENDING の送出を要求する
  ResetStream,
  StopSending,

  // データグラム
  Datagram,

  // エラー
  Error,

  // セッション拒否 (非 2xx 応答の受信。h2 側の SessionRejected と同じ意味論)
  SessionRejected,

  // GOAWAY 受信 (graceful shutdown の通知。draft-ietf-webtrans-http3-16
  // Section 4.7 により受信後もセッションを継続できるため closed_ は立てない。
  // 末尾に追加し既存バリアントの数値を変えない)
  GoAway,
};

/**
 * WebTransport イベント
 */
struct H3Event {
  H3EventType type;
  int64_t session_id = -1;
  int64_t stream_id = -1;
  std::vector<uint8_t> data;
  uint64_t error_code = 0;
  std::string error_message;
  // SessionRejected 発火時の HTTP status code。他イベントでは 0
  uint32_t status_code = 0;
  // GoAway 発火時の GOAWAY ID。他イベントでは 0
  // (RFC 9114 Section 7.2.6: クライアント→サーバー方向は push ID、
  // サーバー→クライアント方向はクライアントが開始した要求の ID)
  uint64_t goaway_id = 0;
  // SESSION_READY 発火時の受信 CONNECT ヘッダー (疑似ヘッダーを含む)。
  // 他イベントでは空
  std::vector<std::pair<std::string, std::string>> headers;
};

/**
 * WebTransport ストリーム情報
 */
struct StreamInfo {
  int64_t stream_id;
  int64_t session_id;
  bool is_unidirectional;
  bool is_incoming;
  // nghttp3 に書き込み用として登録済みかどうか
  bool is_write_registered;
};

/**
 * WebTransport over HTTP/3 セッション (Sans-IO)
 *
 * HTTP/3 コネクション上で WebTransport セッションを管理
 * QUIC ストリーム/データグラムは Python 側で処理
 */
class H3Session {
 public:
  /**
   * クライアントセッションを作成
   */
  static std::unique_ptr<H3Session> create_client(
      const H3SessionConfig& config);

  /**
   * サーバーセッションを作成
   */
  static std::unique_ptr<H3Session> create_server(
      const H3SessionConfig& config);

  ~H3Session();

  // コピー禁止
  H3Session(const H3Session&) = delete;
  H3Session& operator=(const H3Session&) = delete;

  // ムーブ禁止 (nghttp3 へ登録したコールバックが this を指すため)
  H3Session(H3Session&&) = delete;
  H3Session& operator=(H3Session&&) = delete;

  /**
   * QUIC ストリームからデータを受信
   * @param stream_id ストリーム ID
   * @param data 受信データ
   * @param fin ストリーム終了フラグ
   * @return 処理されたバイト数。HEADERS 境界で分割した場合は nghttp3 への
   *   転送分とバインディング側の保持分を合わせた全量を返す。負値を返した
   *   場合は 0 を返す
   */
  size_t receive_stream_data(int64_t stream_id,
                             const std::vector<uint8_t>& data,
                             bool fin = false);

  /**
   * QUIC データグラムを受信
   * @param data データグラムペイロード
   *
   * 先頭の Quarter Stream ID からセッション ID を復元する。QUIC ストリーム
   * ID の範囲を超えるセッション ID は H3_ID_ERROR で接続を閉じる
   * (draft-ietf-webtrans-http3-16 Section 4 の MUST)。
   *
   * 終了したセッション ID (close_stream による CONNECT ストリームのクローズ
   * / close_session / recv_wt_close_session_cb / クライアントでの非 2xx
   * 応答受信 / サーバー側の reject_session による非 2xx 拒否で session_ids_
   * から削除済み) と、一度も確立されていない
   * セッション ID 宛のデータグラムは破棄して Datagram イベントを発火しない。
   * 根拠は draft-ietf-webtrans-http3-16 Section 4 の「closed session 宛の
   * データの扱いは Section 6 に従う」と、データグラムは再送されず配信保証
   * がないこと (Section 4.1 / RFC 9221)。本対応は仕様の MUST 由来ではなく
   * 実装ポリシーである。受理前 FIN 検知済みセッション (終了を学習済みだが
   * close_stream による後始末前) 宛も破棄する。楽観的送受信は妨げない:
   * クライアントは connect 直後 (200 応答前)、サーバーは CONNECT リクエスト
   * 受信時 (end_headers_cb) に session_ids_ へ挿入される。ただしサーバー側
   * は CONNECT リクエストの処理完了前 (QPACK デコードブロック中を含む) に
   * 届いたデータグラムのみ破棄される (楽観的データグラムの先行到着で喪失
   * し得る。データグラムは再送されず喪失は無害なため許容)
   */
  void receive_datagram(const std::vector<uint8_t>& data);

  /**
   * 送信すべきストリームデータを取得
   * @return (stream_id, data, fin) のリスト
   */
  std::vector<std::tuple<int64_t, std::vector<uint8_t>, bool>>
  get_streams_to_send();

  /**
   * 送信すべきデータグラムを取得
   * @return データグラムのリスト
   */
  std::vector<std::vector<uint8_t>> get_datagrams_to_send();

  /**
   * ローカル起点の単方向ストリーム ID として妥当かを返す
   *
   * QUIC varint の上限内であり、かつ自側の単方向ストリームのビットパターン
   * (クライアント %4==2 / サーバー %4==3) であることを確認する。制御
   * ストリームと QPACK ストリームのバインドで同じ検証を 3 回書いていたため
   * 1 箇所に集約する
   */
  bool is_valid_local_uni_stream_id(int64_t stream_id) const;

  /**
   * QUIC コントロールストリーム ID を設定
   */
  void bind_control_stream(int64_t stream_id);

  /**
   * QPACK エンコーダーストリーム ID を設定
   */
  void bind_qpack_encoder_stream(int64_t stream_id);

  /**
   * QPACK デコーダーストリーム ID を設定
   */
  void bind_qpack_decoder_stream(int64_t stream_id);

  /**
   * WebTransport セッションを開始 (クライアント用)
   * CONNECT リクエストを送信
   * @param stream_id リクエストストリーム ID
   * @param url 接続先 URL (例: "https://example.com/path")
   * @param origin Origin ヘッダー値 (空なら付与しない)
   * @return 成功したかどうか
   */
  bool connect(int64_t stream_id,
               const std::string& url,
               const std::string& origin = "");

  /**
   * WebTransport セッションを受理 (サーバー用)
   *
   * 受理前に CONNECT ストリームが FIN で閉じられていた場合 (受理前 FIN。
   * クライアントが CONNECT 直後に FIN を送った場合に発生し得る) は、
   * 2xx レスポンスの書き出し完了後に自動でセッション終了処理を行い、
   * SessionClosed イベント (error_code 0) を発火する。2xx の書き出しが
   * 完了しない間 (フロー制御等) は終了処理が保留され、セッション ID が
   * session_ids_ に残る (未送信の 2xx を破棄しないための遅延クローズ)。
   * 保留中も送信は send_datagram / open_stream で拒否される。
   *
   * 受理前にピアが送った WT_CLOSE_SESSION カプセル (楽観的送信。
   * draft-ietf-webtrans-http3-16 Section 3.2) は nghttp3 の inq に
   * バッファされ、confirm の処理中に同期処理される (nghttp3 の実装順序に
   * 依存する挙動)。このときセッション終了が検知され、終了済みセッションの
   * 未送信 2xx は破棄される (SessionClosed は 1 回だけ発火する)。
   *
   * reject_session (非 2xx 拒否) で session_ids_ から削除済みのセッション
   * に対して呼んだ場合は false を返す (受理不可能の明示)。非 2xx で拒否
   * されたセッションは一度も確立されていない (draft-ietf-webtrans-http3-16
   * Section 3.2 の「サーバーの視点では、2xx 応答を送信した時点でセッション
   * が確立される」) ため、誤用経路で submit / confirm に進むと受理前に
   * バッファされた WT_CLOSE_SESSION カプセルが処理されて SessionClosed が
   * 発火し、終了通知の意味論に反する。false を返すことで誤用経路は
   * submit / confirm に進まず、安全側で失敗する。
   * @param stream_id セッションストリーム ID
   * @return 成功したかどうか
   */
  bool accept_session(int64_t stream_id);

  /**
   * WebTransport セッションを拒否 (サーバー用)
   *
   * 非 2xx 応答で拒否されたセッションは一度も確立されていない
   * (draft-ietf-webtrans-http3-16 Section 3.2 の「サーバーの視点では、2xx
   * 応答を送信した時点でセッションが確立される」) ため、session_ids_ から
   * セッション ID を削除する (SessionClosed イベントは発火しない。黙って
   * 削除)。受理前 FIN 検知済みセッション (pending_pre_accept_fin_session_ids_)
   * のエントリも除去する。2xx を渡した場合は削除しない (2xx 送出は確立
   * 条件。accept_session は 200 固定のため、2xx 非 200 応答は本 API で生成
   * する)。accept_session で受理済みのセッションに呼んだ場合は未定義 (誤用)。
   * 非 2xx 拒否後に accept_session を呼んだ場合 (もう一つの誤用経路) は
   * false を返す (受理不可能の明示。詳細は accept_session の docstring を
   * 参照)。
   *
   * RFC 9110 Section 15.5.6 は 405 応答に Allow ヘッダーを含めることを MUST
   * とする。status_code が 405 のときは Allow: CONNECT を応答ヘッダーに
   * 含める。非 WebTransport リクエスト (通常の HTTP リクエスト、:authority
   * のみの古典 CONNECT、未知の :protocol の extended CONNECT 等) への 405
   * 応答も end_headers_cb から本 API で送出する。非 WebTransport リクエスト
   * では session_ids_ 等に対象がなく、非 2xx 時の削除は no-op になる。
   * @param stream_id セッションストリーム ID
   * @param status_code HTTP ステータスコード
   */
  void reject_session(int64_t stream_id, int status_code);

  /**
   * WebTransport ストリームを開く
   *
   * 終了したセッション ID では false を返す (draft-ietf-webtrans-http3-16
   * Section 6 の MUST 「セッション終了を学習したエンドポイントは、新しい
   * ストリームも開いてはならない (it MUST NOT send any new datagrams or
   * open any new streams)」)。セッション終了の検知は session_ids_ の
   * メンバーシップ確認で行い、受理前 FIN を検知したセッション (終了を
   * 学習済みだが close_stream による後始末前) も同様に拒否する。一度も
   * 確立されていないセッション ID でも false を返す (本ライブラリの
   * 意味論)。セッション確立前の楽観的オープン
   * (draft-ietf-webtrans-http3-16 Section 4) は妨げない: クライアントは
   * connect 直後に session_ids_ へ挿入されるため。サーバー側は受理前
   * (accept_session 前) の open_stream は nghttp3 の wt.session 未設定に
   * より元々失敗する (既存の制約)
   * @param session_id セッション ID
   * @param stream_id QUIC ストリーム ID
   * @param is_unidirectional 単方向ストリームかどうか
   * @return 成功したかどうか
   */
  bool open_stream(int64_t session_id,
                   int64_t stream_id,
                   bool is_unidirectional);

  /**
   * WebTransport ストリームにデータを送信
   *
   * stream_info_ に未登録のストリーム (セッション ID を復元できない) への
   * 送信と、受信済みの単方向ストリーム (クライアント起点 %4==2 / サーバー
   * 起点 %4==3) への送信は黙って無視する。
   * @param stream_id ストリーム ID
   * @param data 送信データ
   * @param fin ストリーム終了フラグ
   */
  void send_stream_data(int64_t stream_id,
                        const std::vector<uint8_t>& data,
                        bool fin = false);

  /**
   * WebTransport データグラムを送信
   *
   * session_ids_ に含まれないセッション ID (終了した・一度も確立されて
   * いないセッションの ID) への送信は黙って無視する。セッション終了の
   * 検知は session_ids_ のメンバーシップ確認で行い、セッション ID の
   * 削除経路 (close_stream による CONNECT ストリームのクローズ /
   * close_session / recv_wt_close_session_cb / クライアントでの非 2xx
   * 応答受信 / サーバー側の reject_session による非 2xx 拒否) がすべて
   * session_ids_ からセッション ID を削除することに
   * 依存する。加えて、受理前 FIN を検知したセッション (終了を学習済みだ
   * が close_stream による後始末前。この間は session_ids_ に含まれたまま)
   * への送信も黙って無視する。
   * 根拠は draft-ietf-webtrans-http3-16 Section 6 の MUST 「セッション
   * 終了を学習したエンドポイントは、新しいデータグラムを送信しては
   * ならない (it MUST NOT send any new datagrams or open any new
   * streams)」。セッション確立前の楽観的送信 (draft-ietf-webtrans-http3-16
   * Section 4) は妨げない: クライアントは connect 直後に、サーバーは
   * CONNECT リクエスト受信時 (end_headers_cb) に session_ids_ へ挿入される
   * @param session_id セッション ID
   * @param data データグラムペイロード
   */
  void send_datagram(int64_t session_id, const std::vector<uint8_t>& data);

  /**
   * WebTransport ストリームを閉じる (nghttp3 にクローズを通知)
   *
   * QUIC 側で RESET_STREAM を送った後、対向から RESET_STREAM を受信した
   * 後、または CONNECT ストリームの FIN 受信後 (受信側のストリームクローズ
   * の検知) に呼び出す。CONNECT ストリーム (セッション ID 自身) のリセット
   * とクリーンクローズ (FIN) はセッション終了の正当な経路であり
   * (draft-ietf-webtrans-http3-16 Section 6 のセッション終了条件の 1 つ目)、
   * セッションに属するストリームの後始末を行って SessionClosed イベントを
   * 発火する。SessionClosed イベントの error_code は、リセット経路では QUIC
   * STREAM_RESET のアプリエラーコード、FIN 経路では 0 (WT_CLOSE_SESSION 無し
   * のクリーンクローズは error code 0 かつ空のエラー文字列の WT_CLOSE_SESSION
   * と等価。draft-ietf-webtrans-http3-16 Section 6) であり、error_message は
   * 空である。高レベル Server ではピア由来の CONNECT ストリームのリセット時に
   * on_stream_reset (セッション ID 付き) に続いて on_session_closed が発火する
   * (FIN 経路とローカル起因のリセットでは on_session_closed のみ)。FIN 経路の
   * 受信時に低レベル API (h3 層) は応答 FIN や RESET_STREAM を送出しない。
   * 高レベル Client では CONNECT ストリームの送信側が half-closed のままに
   * なり、ピアが完全クローズを待つ場合の相互運用に影響し得る (既知の制約。
   * 高レベル Server は SESSION_CLOSED ハンドラで QUIC 直接注入による応答 FIN
   * を送出する)
   * @param stream_id ストリーム ID
   * @param error_code エラーコード (QUIC STREAM_RESET のアプリエラーコード。
   *   FIN 経路では 0 を渡す)
   * @return クローズされたストリームが属するセッション ID。
   *   CONNECT ストリーム (セッション ID は CONNECT ストリーム ID そのもの。
   *   draft-ietf-webtrans-http3-16 Section 2.2) の場合は 1 回目のクローズでは
   *   ストリーム ID 自身を返す (セッション終了後は session_ids_ から削除される
   *   ため、2 回目以降は -1 を返す)。クライアントが非 2xx 応答を受信した
   *   セッション (確立されず session_ids_ から削除済み) と、サーバー側の
   *   reject_session (非 2xx 拒否) で拒否されたセッションの CONNECT ストリーム
   *   は 1 回目から -1 を返す。
   *   セッション ID を復元できない場合 (制御ストリーム・QPACK ストリーム・
   *   WT ヘッダー未受信のままリセットされたストリーム等) は -1 を返す。
   *   コネクションが無い場合も -1 を返す。
   */
  int64_t close_stream(int64_t stream_id, uint64_t error_code = 0);

  /**
   * WebTransport ストリームをリセットする
   *
   * nghttp3 への通知は close_stream と同じ。close_stream の戻り値
   * (セッション ID) は破棄する。高レベル API では QUIC RESET_STREAM
   * 送出と合わせて使う。
   *
   * CONNECT ストリーム以外は、アプリの 32bit エラーコードを
   * WT_APPLICATION_ERROR レンジへリマップしてから nghttp3 に渡す
   * (draft-ietf-webtrans-http3-16 Section 4.4)。CONNECT ストリームは
   * リマップしない。error_code が 0xffffffff を超える場合は
   * std::invalid_argument を投げる。
   *
   * @param stream_id ストリーム ID
   * @param error_code アプリケーションエラーコード (データストリーム) または
   *   HTTP/3 エラーコード (CONNECT 等)
   */
  void reset_stream(int64_t stream_id, uint64_t error_code = 0);

  /**
   * ストリームの書き込み側をシャットダウンする
   *
   * nghttp3 に書き込み側の終了 (SHUT_WR) を伝える。ピアの STOP_SENDING を
   * 受けたときに高レベル層が呼ぶ。QUIC RESET_STREAM の送出は ngtcp2 が
   * 行う (RFC 9000 Section 3.5 は Ready / Send 状態での送出を MUST、Data Sent
   * 状態での延期を MAY と定める) ため、ここでは送出しない。
   *
   * シャットダウン済みのストリームへの send_stream_data は no-op になる。
   * nghttp3 は SHUT_WR のストリームを送出対象にしないが、no-op にしないと
   * 未送信データが stream_buffers_ に積み上がったまま残る。
   *
   * 受信方向は生存したままである。読み取り側の中断 (close_stream /
   * reset_stream) はストリーム全体を破棄するため使わない。ピアが送信を
   * 続けるデータは引き続き受信する。
   *
   * 接続が無い・閉じている場合は no-op (Http3Connection::shutdown_stream_write
   * と同じ入力契約)。
   *
   * @param stream_id ストリーム ID
   */
  void shutdown_stream_write(int64_t stream_id);

  /**
   * 送信時のエラーコードをワイヤ用に変換する
   *
   * CONNECT ストリーム (session_ids_) 以外は WT_APPLICATION_ERROR へ
   * リマップする。対向 RESET_STREAM 受信で stream_info_ が消えた後の
   * ローカル abort でも Section 4.4 の MUST を満たすため、stream_info_
   * の有無には依存しない。高レベル層が quic_connection.reset_stream に
   * 渡す値の算出に使う (H3Session::reset_stream 側でも同じ変換を行う)。
   * error_code が 0xffffffff を超える場合は std::invalid_argument を投げる。
   */
  uint64_t map_send_error_code(int64_t stream_id, uint64_t error_code) const;

  /**
   * WebTransport セッションを閉じる
   * @param session_id セッション ID
   * @param error_code エラーコード
   * @param error_message エラーメッセージ
   */
  void close_session(int64_t session_id,
                     uint64_t error_code = 0,
                     const std::string& error_message = "");

  /**
   * 次のイベントを取得
   * @return イベント (なければ nullopt)
   */
  std::optional<H3Event> next_event();

  /**
   * 必要な QUIC ストリーム ID のリストを取得
   * @return 必要なストリームの種類と方向のリスト
   */
  std::vector<std::pair<std::string, bool>> get_required_streams() const;

  /**
   * 接続が閉じられたか
   *
   * 接続エラーを意味する nghttp3 の負値 return のときのみ真になる。GOAWAY 受信
   * (graceful shutdown の通知) では真にならず、セッションを継続できる
   */
  bool is_closed() const;

  /**
   * 対向の SETTINGS で WebTransport over HTTP/3 が有効か
   * (wt_enabled / enable_connect_protocol / h3_datagram が全て 1)
   *
   * クライアント用。サーバーセッションでは nghttp3 が対向の
   * ENABLE_CONNECT_PROTOCOL を記録しないため常に偽になる
   * (draft-ietf-webtrans-http3-16 Section 3.1)
   */
  bool is_webtransport_ready() const;

  /**
   * 確立されたセッション ID のリストを取得
   */
  std::vector<int64_t> get_session_ids() const;

  /**
   * セッションに属するストリームを取得
   */
  std::vector<StreamInfo> get_session_streams(int64_t session_id) const;

  /**
   * クライアントからの双方向ストリームの最大数を設定 (サーバー用)
   * リクエストストリームを受け入れる前に呼び出す必要がある。
   * 累積最大数は単調増加のみ許可し、減少値は ValueError
   * (C++ 側の std::invalid_argument) で拒否する。未接続・closed・
   * 非サーバー時は黙って無視する。
   * @param max_streams 最大ストリーム数
   */
  void set_max_client_streams_bidi(uint64_t max_streams);

  /**
   * ストリームの QUIC フロー制御ブロックを通知
   *
   * ストリームが QUIC フロー制御でブロックされたことを nghttp3 に伝え、
   * スケジューラから外す。クライアント双方向ストリーム (% 4 == 0) のみ
   * 即時にスケジューラから外れ、単方向ストリームはスケジューラから
   * 外れないためブロック直後に 1 回の書き込みが通る。
   * 存在しないストリームは no-op。
   * @param stream_id ストリーム ID
   */
  void block_stream(int64_t stream_id);

  /**
   * ストリームの QUIC フロー制御ブロック解除を通知
   *
   * block_stream でブロックしたストリームの解除を nghttp3 に伝え、
   * スケジューリングを再開する。GOAWAY 受信 (graceful shutdown) 後も
   * 既存ストリームのフロー制御ブロック操作は有効なため、closed_ は
   * 見ない (H3Session の閉鎖は QUIC コネクション層が担う)
   * @param stream_id ストリーム ID
   * @return 成功したかどうか (存在しないストリームは成功扱い。メモリ
   *  不足の場合のみ false。コネクションが無い場合は false)
   */
  bool unblock_stream(int64_t stream_id);

  /**
   * 同時ストリーム数のヒントを設定
   *
   * QPACK デコーダーの内部リソース消費のヒント (decoder stream の長さ
   * 制限)。設定値はそのまま反映され、100 との大きい方が実効値になる
   * (nghttp3 内部の実効下限は 100)。
   * @param n 同時ストリーム数のヒント
   */
  void max_concurrent_streams(size_t n);

  /**
   * セッション ID が有効 (確立済みで受理前 FIN の後始末が済んでいない) かを返す
   *
   * `session_ids_` にあり、かつ受理前 FIN の保留・受理済み集合のどちらにも
   * 無い場合のみ true。データグラム受信・ストリーム開設・カプセル送出の
   * 各経路で同じ 3 条件を判定していたため 1 箇所に集約する
   */
  bool is_active_session(int64_t session_id) const;

  /**
   * テスト専用: ストリームの送信バッファエントリが存在するか
   *
   * 恒久的な公開 API ではなく、テストでのバッファ解放検証にのみ使う。
   * @param stream_id ストリーム ID
   * @return エントリが存在する場合は true、存在しない場合は nullopt
   */
  std::optional<bool> has_stream_buffer(int64_t stream_id) const;

  /**
   * テスト専用: QPACK デコードブロック中 fin の保留記録に含まれるか
   *
   * 恒久的な公開 API ではなく、テストでの記録・除去の検証にのみ使う。
   * @param stream_id ストリーム ID
   * @return 記録に含まれる場合は true、含まれない場合は nullopt
   */
  std::optional<bool> has_pending_qpack_blocked_fin_stream(
      int64_t stream_id) const;

  /**
   * テスト専用: 受信途中のヘッダーブロックのエントリが存在するか
   *
   * 恒久的な公開 API ではなく、テストでの解放検証にのみ使う。
   * @param stream_id ストリーム ID
   * @return エントリが存在する場合は true、存在しない場合は nullopt
   */
  std::optional<bool> has_pending_headers(int64_t stream_id) const;

  /**
   * ストリームが書き込み可能か確認
   *
   * @param stream_id ストリーム ID
   * @return nghttp3_conn_is_stream_writable2 の結果。接続が閉じている場合は nullopt
   */
  std::optional<int> stream_writable(int64_t stream_id) const;

  /**
   * ストリームの全送信データが QUIC スタックに受け渡し済みか確認
   *
   * write offset ベースの判定であり、ACK は考慮しない。新たに送信した
   * データは get_streams_to_send() による送信処理の後に反映される。
   * 存在しないストリームは受け渡し済み扱い (1) になる。
   * @param stream_id ストリーム ID
   * @return 受け渡し済みなら 1、未了なら 0、コネクションが無いか閉じている
   *   場合は nullopt
   */
  std::optional<int> stream_flushed(int64_t stream_id) const;

  /**
   * ストリームが属する WebTransport セッション ID を取得
   *
   * WebTransport データストリーム以外 (CONNECT ストリーム自身・制御
   * ストリーム・QPACK ストリーム) はセッション ID を持たない。
   * @param stream_id ストリーム ID
   * @return セッション ID。ストリームが存在しない場合、WebTransport
   *   データストリームでない場合、コネクションが無いか閉じている場合は
   *   nullopt
   */
  std::optional<int64_t> stream_wt_session_id(int64_t stream_id) const;

  /**
   * リクエストヘッダーの Origin を検証する (サーバー用)
   *
   * 許可オリジンリスト (allowed_origins) が空 (未設定) の場合は常に受理し、
   * Origin ヘッダーが無いリクエストも受理する (仕様上 Origin は非ブラウザ
   * クライアントでは OPTIONAL)。Origin ヘッダーが複数ある場合、値が空の
   * 場合、許可リストと一致しない場合は拒否する。照合はバイト列の完全一致
   * であり、RFC 6454 の origin 正規化 (デフォルトポートの省略やホスト名の
   * 大文字小文字) は行わない。
   * @param headers 受信したリクエストヘッダー
   * @return 受理してよい場合は true
   */
  bool verify_origin(
      const std::vector<std::pair<std::string, std::string>>& headers) const;

  /**
   * nghttp3 の read_data コールバックから呼ばれる
   * stream_buffers_ からデータを取得して返す
   */
  nghttp3_ssize read_data_callback(int64_t stream_id,
                                   nghttp3_vec* vec,
                                   size_t veccnt,
                                   uint32_t* pflags) noexcept;

 private:
  H3Session(bool is_server, const H3SessionConfig& config);

  bool initialize();

  // nghttp3 コールバック
  static int acked_stream_data_cb(nghttp3_conn* conn,
                                  int64_t stream_id,
                                  uint64_t datalen,
                                  void* conn_user_data,
                                  void* stream_user_data) noexcept;
  static int stream_close_cb(nghttp3_conn* conn,
                             int64_t stream_id,
                             uint64_t app_error_code,
                             void* conn_user_data,
                             void* stream_user_data) noexcept;
  static int recv_data_cb(nghttp3_conn* conn,
                          int64_t stream_id,
                          const uint8_t* data,
                          size_t datalen,
                          void* conn_user_data,
                          void* stream_user_data) noexcept;
  static int deferred_consume_cb(nghttp3_conn* conn,
                                 int64_t stream_id,
                                 size_t consumed,
                                 void* conn_user_data,
                                 void* stream_user_data) noexcept;
  static int begin_headers_cb(nghttp3_conn* conn,
                              int64_t stream_id,
                              void* conn_user_data,
                              void* stream_user_data) noexcept;
  static int recv_header_cb(nghttp3_conn* conn,
                            int64_t stream_id,
                            int32_t token,
                            nghttp3_rcbuf* name,
                            nghttp3_rcbuf* value,
                            uint8_t flags,
                            void* conn_user_data,
                            void* stream_user_data) noexcept;
  static int end_headers_cb(nghttp3_conn* conn,
                            int64_t stream_id,
                            int fin,
                            void* conn_user_data,
                            void* stream_user_data) noexcept;
  static int end_stream_cb(nghttp3_conn* conn,
                           int64_t stream_id,
                           void* conn_user_data,
                           void* stream_user_data) noexcept;
  static int stop_sending_cb(nghttp3_conn* conn,
                             int64_t stream_id,
                             uint64_t app_error_code,
                             void* conn_user_data,
                             void* stream_user_data) noexcept;
  static int reset_stream_cb(nghttp3_conn* conn,
                             int64_t stream_id,
                             uint64_t app_error_code,
                             void* conn_user_data,
                             void* stream_user_data) noexcept;
  static int shutdown_cb(nghttp3_conn* conn,
                         int64_t id,
                         void* conn_user_data) noexcept;
  static int recv_settings2_cb(nghttp3_conn* conn,
                               const nghttp3_proto_settings* settings,
                               void* conn_user_data) noexcept;
  static int recv_wt_data_cb(nghttp3_conn* conn,
                             int64_t session_id,
                             int64_t stream_id,
                             const uint8_t* data,
                             size_t datalen,
                             void* conn_user_data,
                             void* stream_user_data) noexcept;
  // 対向からの WT_CLOSE_SESSION カプセル受信
  static int recv_wt_close_session_cb(nghttp3_conn* conn,
                                      int64_t session_id,
                                      uint32_t wt_error_code,
                                      const uint8_t* msg,
                                      size_t msglen,
                                      void* conn_user_data,
                                      void* stream_user_data) noexcept;

  // ヘルパー
  void push_event(H3Event event);

  // WT_CLOSE_SESSION のエラーメッセージ不正 (1024 バイト超・4 バイト未満の
  // 不正な長さ・不正 UTF-8。draft-ietf-webtrans-http3-16 Section 6 の MUST:
  // H3_MESSAGE_ERROR での CONNECT ストリームのリセット) を検知した際のリセット処理。
  // receive_stream_data の負値分岐と accept_session の確認失敗分岐から
  // 呼ばれる。nghttp3 の公開 API に reset_stream_cb を発火させる手段がない
  // ため、QUIC RESET_STREAM の送出は高レベル層の既存変換 (ResetStream
  // イベント → quic_connection.reset_stream) に委ね、ここではイベントを
  // 明示 push する
  void handle_wt_close_session_error(int64_t session_id);

  // セッションに属するストリームの送信バッファとストリーム情報を削除する
  // close_session / recv_wt_close_session_cb / close_stream (CONNECT ストリーム
  // のクローズ経路。リセットと FIN の両方) から呼ばれる
  void erase_session_streams(int64_t session_id);

  // 遅延クローズ保留中に WT_CLOSE_SESSION を受信したセッションの未送信
  // 2xx を破棄する (pending_stale_2xx_discard_session_ids_ の処理)。
  // receive_stream_data が nghttp3_conn_read_stream2 から戻った後 (再入防止
  // のためコールバック内では実行できない) と、accept_session が confirm から
  // 戻った後 (アプリ呼び出しのため直接実行できる) の両方から呼ばれる
  void discard_stale_2xx();

  // nghttp3 への読み取りと負値時の共通処理。WT_CLOSE_SESSION 由来の
  // ストリームエラー分離・Error イベント push・closed_ 設定を行う。
  // 戻り値は nghttp3_conn_read_stream2 の戻り値そのものであり、呼び出し側で
  // 負値を 0 に正規化する
  nghttp3_ssize read_from_nghttp3(int64_t stream_id,
                                  const uint8_t* data,
                                  size_t length,
                                  bool fin);

  // 対向の単方向ストリームを分類し、制御ストリームの SETTINGS に含まれる
  // draft-17 の SETTINGS_WT_ENABLED (0x20b8933b) を検出する。nghttp3 は
  // 未知の SETTINGS ID を破棄するため、受信 SETTINGS の codepoint を
  // draft-16 の 0x2c7cf000 に読み替えて nghttp3 へ渡す
  // (draft-ietf-webtrans-http3-17 Section 3.1 / Section 7.1)。
  //
  // 戻り値が true の場合はこの関数が受信データを処理したことを表し、
  // forwarded に nghttp3 へ渡すデータが入る。forwarded が空で fin が false
  // の場合は、SETTINGS フレームの到着待ちとしてデータを保持している。
  // 戻り値が false の場合は呼び出し側の通常経路で nghttp3 へ渡す
  bool handle_peer_uni_stream_data(int64_t stream_id,
                                   const std::vector<uint8_t>& data,
                                   bool fin,
                                   std::vector<uint8_t>* forwarded,
                                   bool* forwarded_fin);

  // 制御ストリームの SETTINGS フレームを増分で解釈する。フレームが
  // 分割到着しても状態を保持し、フレーム全体が揃ったら true を返す
  bool parse_peer_control_settings();

  // 完全な SETTINGS フレームを含む制御ストリームのバッファについて、
  // draft-17 の SETTINGS_WT_ENABLED を draft-16 の codepoint に置き換える。
  // nghttp3 に WebTransport 対応を認識させるために必要である
  void rewrite_peer_settings_codepoint();

  // ピア起点の単方向ストリーム ID かを返す
  // (クライアントは %4==3、サーバーは %4==2)
  bool is_remote_uni_stream_id(int64_t stream_id) const;

  // 双方向ストリームのフレーム境界を観測し、WT_STREAM (0x41) が最初の
  // フレーム以外で現れたら true を返す。nghttp3 は WebTransport 有効時の
  // 新規双方向ストリームに MAYBE_WT_DATA を立てるため、HEADERS の後に
  // WT_STREAM が来ても受理してしまう。draft-17 Section 4.3 の MUST
  // (WT_STREAM は双方向ストリームの最初のバイト列に限る) をバインディング
  // 層で強制する
  bool observe_bidi_stream_frame(int64_t stream_id,
                                 const std::vector<uint8_t>& data);

  // nghttp3 からの復帰後の共通処理。受理前 FIN 検知・QPACK ブロック中 FIN
  // 検知と移行・保留 FIN の後始末・遅延 2xx 破棄を行う。fin には実際に
  // nghttp3 へ渡した fin を渡す。保持に託した fin では呼ばず、保持投入時に
  // 保持の fin で別途呼ぶ。read_from_nghttp3 の後と保持データの投入後に呼ぶ
  void process_after_read(int64_t stream_id, bool fin);

  // nghttp3_conn_read_stream2 が負値を返したときの共通処理。接続エラーの
  // 通知 (Error イベント)・受理前 WT_CLOSE_SESSION の不正メッセージの
  // リセット処理・closed_ の設定を行う。呼び出し元は戻り値をそのまま返す
  void handle_read_error(int64_t stream_id, nghttp3_ssize consumed);

  // nghttp3 が不正な WT_CLOSE_SESSION カプセルを検知して CONNECT ストリームを
  // H3_MESSAGE_ERROR で abort したセッションを後始末する。nghttp3 1.20.0
  // 以降はカプセルの長さ不正を内部で WT エラーとして扱い、WT セッションを
  // CLOSED にしてデータストリームを WT_SESSION_GONE で abort したうえで
  // CONNECT ストリームを H3_MESSAGE_ERROR でリセットする (read_stream2 は
  // 正値を返す)。コールバック内で nghttp3 を呼べないため reset_stream_cb で
  // 検知を記録し、read_stream2 または confirm から戻った後にこの関数で
  // バインディング側のセッション状態を削除して SessionClosed を積む
  void process_pending_wt_message_error_sessions();

  // 保留したサーバー側クライアント起動双方向ストリームの FIN のうち、
  // CONNECT ストリームではないと判定できたものを nghttp3 へ届ける。
  // ヘッダーが nghttp3 へ未投入 (QPACK デコードブロック中の保持を含む) の
  // 間と、CONNECT ストリーム (受理確定後の close_stream まで) は保留する。
  // nghttp3_conn_read_stream2 から戻った後 (コールバック外) に呼ぶ
  void flush_held_fins();

  // 保持した HEADERS 後続バイトのうち投入可能になったものを nghttp3 へ
  // 投入する。コールバック外からのみ呼ぶ。closed_ または接続なしでは何も
  // しない。順序保証は同一ストリーム内のバイト順のみである
  void flush_unblocked_held_data();

  // 受理前ストリームの受信バイトを計数し、上限 (config_ の
  // wt_pre_accept_buffer_limit) を超えたら WT_BUFFERED_STREAM_REJECTED で
  // 拒否する。read_from_nghttp3 が nghttp3_conn_read_stream2 から戻った後
  // (コールバック外) に呼ぶ。length は nghttp3 へ渡したバイト数、consumed は
  // read_stream2 の戻り値 (非負) であり、length - consumed が nghttp3 内部に
  // 取り込まれた受理前バッファ量になる
  void enforce_pre_accept_buffer_limit(int64_t stream_id,
                                       size_t length,
                                       size_t consumed,
                                       bool fin);

  // ストリーム単位の受理前計数状態を破棄する (ストリームのクローズ時)
  void forget_pre_accept_stream(int64_t stream_id);

  // セッション単位の受理前計数状態を破棄する (セッションの受理確定・終了時)
  void forget_pre_accept_session(int64_t session_id);

  // WT_CLOSE_SESSION の Application Error Message が不正 (1024 バイト超・
  // 4 バイト未満の不正な長さ・不正 UTF-8) の検知を保留したセッション ID。recv_wt_close_session_cb が
  // コールバック内で nghttp3 を呼べない (再入防止) ため検知のみを行い、
  // receive_stream_data (read_stream2 の戻り後) または accept_session
  // (confirm の失敗分岐) で handle_wt_close_session_error を実行する。
  // 1 回の read_stream2 呼び出しで処理されるストリームは 1 つだけのため、
  // 保留は高々 1 件である
  std::optional<int64_t> pending_wt_close_session_error_session_id_;

  // nghttp3 が H3_MESSAGE_ERROR で abort した CONNECT ストリームのセッション ID。
  // reset_stream_cb が記録し、process_pending_wt_message_error_sessions が
  // 後始末する。1 回の read_stream2 呼び出しで処理されるセッションは高々 1 件
  // だが、confirm と通常読み取りの両方から記録され得るため集合にする
  std::set<int64_t> pending_wt_message_error_session_ids_;

  bool is_server_;
  H3SessionConfig config_;
  nghttp3_conn* conn_ = nullptr;

  // イベントキュー
  std::deque<H3Event> events_;

  // FIN を nghttp3 へ届けている最中の CONNECT ストリーム ID (それ以外は -1)。
  // nghttp3 は FIN を受けたセッションの CONNECT ストリーム自身にも
  // WT_SESSION_GONE の RESET_STREAM / STOP_SENDING を要求する。セッションの
  // 終了は SessionClosed で通知し、高レベル層は CONNECT ストリームを FIN で
  // 閉じるため (draft-ietf-webtrans-http3-17 Section 6 の「受信側は CONNECT
  // ストリームを閉じるかリセットする」を満たす)、この要求はイベント化しない
  int64_t processing_ctrl_fin_stream_id_ = -1;

  // ストリームデータ (送信待ち)
  struct StreamBuffer {
    std::vector<uint8_t> data;
    // nghttp3 に渡済みのオフセット。未 ACK でも再送しないために進める
    size_t offset = 0;
    bool fin = false;
  };
  std::map<int64_t, std::deque<StreamBuffer>> stream_buffers_;

  // 送信待ちデータグラム
  std::deque<std::vector<uint8_t>> pending_datagrams_;

  // 現在受信中のヘッダー。begin_headers_cb で作成し end_headers_cb で削除する
  // (受信途中のままストリームが終了した場合は close_stream でも削除する。
  // QPACK デコードブロック中のまま終了すると end_headers_cb が発火しないため
  // 必須)
  std::map<int64_t, std::vector<std::pair<std::string, std::string>>>
      pending_headers_;

  // WebTransport セッション管理
  std::set<int64_t> session_ids_;

  // 受理が確定した (nghttp3 の confirm / 2xx 応答処理が完了した) セッション
  // ID。session_ids_ は CONNECT リクエスト受信時 / connect() 時に挿入される
  // ため、受理前バッファの計数対象の判定にはこちらを使う
  std::set<int64_t> accepted_session_ids_;

  // 受理前ストリームの累計受信バイト (stream_id → 累計) とそのセッション ID。
  // セッションの受理確定時にセッション単位でまとめて破棄するために両方保持する
  std::map<int64_t, uint64_t> pre_accept_buffered_bytes_;
  std::map<int64_t, int64_t> pre_accept_stream_session_ids_;

  // 上限超過で拒否した受理前ストリーム。nghttp3_conn_close_stream 後のデータ
  // 再投入で nghttp3 がストリームを再生成し、ストリームタイプの誤解釈や
  // glitch レート制限の消費を招くため、以後のデータは nghttp3 へ渡さない。
  // ピアの FIN で解放する。RESET_STREAM では解放しない (close_stream は
  // アプリ起点のリセットからも呼ばれ、その場合はピアが送信を続け得る)
  std::set<int64_t> rejected_pre_accept_stream_ids_;

  // end_stream コールバックで FIN を検知した CONNECT ストリームのセッション
  // ID (セッション終了の後始末の保留集合)。コールバック内では nghttp3 を
  // 再度呼ばず (再入防止)、receive_stream_data が nghttp3_conn_read_stream2
  // から戻った後に close_stream で処理する。1 回の read_stream2 呼び出しで
  // 処理されるストリームは 1 つだけのため、実際に入るのは高々 1 件
  std::set<int64_t> pending_fin_session_ids_;

  // receive_stream_data の fin 引数で検知した受理前 FIN (サーバーが応答を
  // 送信する前に CONNECT ストリームが FIN で閉じられた) のセッション ID。
  // 受理前 FIN では end_stream コールバックが発火しないため fin 引数で
  // 直接検知する (発生理由の詳細は receive_stream_data の実装コメント)。
  // accept_session による受理と 2xx レスポンスの書き出し完了後に
  // close_stream で後始末する
  std::set<int64_t> pending_pre_accept_fin_session_ids_;

  // nghttp3 へ渡さず保留したサーバー側クライアント起動双方向ストリームの
  // FIN。CONNECT ストリームの受理前に FIN を渡すと nghttp3 はストリームを
  // READ_EOF にし、その後の nghttp3_conn_submit_wt_response を
  // NGHTTP3_ERR_INVALID_STATE で拒否する (draft-17 対応の WebTransport
  // 実装以降)。受理前 FIN でも 2xx を送出してから終了する意味論を保つため、
  // CONNECT ストリームの FIN は受理確定 (2xx の書き出し完了) 後の
  // close_stream まで保留する。CONNECT 以外と判定できたストリームの FIN は
  // flush_held_fins が即座に nghttp3 へ届ける
  std::set<int64_t> held_server_bidi_fin_stream_ids_;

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
  // 到達せず fin は喪失する。
  //
  // なお受理前 FIN は nghttp3 へ渡さず保留する (read_from_nghttp3) ため、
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
  std::set<int64_t> pending_qpack_blocked_fin_stream_ids_;

  // QPACK デコードブロック中の DATA パイプラインによるヒープ破壊を防ぐ
  // フレーム境界ガードの per-stream 状態。nghttp3 は QPACK デコードブロック
  // 検知時にフィールドセクションより後ろの残バイト (DATA フレーム等) を
  // ストリーム内部の inq へ取り込み、ブロック解除時の再処理で異常挙動
  // (ヒープ破壊・無限ループ) を起こす。バインディング側で HEADERS フレーム
  // 境界より後ろのバイトを保持し、QPACK デコード完了 (end_headers_cb 発火
  // 後) に投入することで inq への混入を排除する。詳細は receive_stream_data
  // の実装コメントを参照
  struct HeadersFrameGuard {
    // 先頭フレームの種別・長さの解釈が完了したか
    bool header_parsed = false;
    // 先頭フレームが HEADERS (0x01) か (header_parsed が true のとき有効)
    bool is_headers = false;
    // HEADERS フレーム全体の長さ (種別 varint + 長さ varint + ペイロード)。
    // is_headers が true のとき有効
    uint64_t headers_total_len = 0;
    // 当該ストリームで nghttp3 へ転送済みの HEADERS バイト数
    size_t headers_forwarded = 0;
    // 先頭フレーム未解釈の間に届いた先頭バイトの蓄積 (フレームヘッダーの
    // 分割到着に備える。解釈完了後は空になる)
    std::vector<uint8_t> parse_prefix;
    // HEADERS 境界より後ろの保持バイト (ブロック解除後に順序を保って投入)。
    // 代入は HEADERS 完結時の初回分割のみで行い、以降は追記のみのため
    // 上書き喪失はない
    std::vector<uint8_t> held_data;
    // 保持バイトとともに届いた fin (保持データの末尾に付随する)
    bool held_fin = false;
  };
  // フレーム境界ガードの per-stream 管理。対象はクライアント起点双方向
  // (%4==0) の新規ストリームのみである。先頭が HEADERS でないストリーム
  // (WT データ等) のエントリも、後続読み取りの素通し判定に使うため
  // close_stream まで保持する。除去は close_stream でのみ行うため、
  // close されずに放置されるストリーム (拒否済み・非 CONNECT 等) の
  // 小規模エントリは接続終了まで残留する (同時並行数ではなく lifetime
  // total では無界になり得る既知の制約)
  std::map<int64_t, HeadersFrameGuard> headers_guards_;

  // 受理前 FIN を検知したセッションのうち、accept_session で受理済みの
  // セッション ID。2xx レスポンスの書き出し完了 (stream_flushed) を
  // 確認してから close_stream で後始末する
  std::set<int64_t> pre_accept_fin_accepted_session_ids_;

  // 遅延クローズ保留中 (pre_accept_fin_accepted_session_ids_ に含まれる)
  // に WT_CLOSE_SESSION を受信したセッション ID、および accept_session の
  // confirm 処理中 (accepting_session_id_ と一致) に発火したセッション ID。
  // どちらも未送信の 2xx を破棄するため close_stream を実行する必要がある
  // が、recv_wt_close_session_cb は nghttp3_conn_read_stream2 の処理中に
  // 同期発火するため、コールバック内で nghttp3 を呼ぶと再入になる。
  // receive_stream_data が read_stream2 から戻った後、または accept_session
  // が confirm から戻った後 (アプリ呼び出しのため直接実行できる) に
  // close_stream で破棄する (pending_fin_session_ids_ と同じパターン)
  std::set<int64_t> pending_stale_2xx_discard_session_ids_;

  // accept_session の confirm 処理中のセッション ID (処理中でなければ -1)。
  // confirm の処理中に発火する recv_wt_close_session_cb (受理前にバッファ
  // された WT_CLOSE_SESSION カプセルの同期処理) の破棄記録条件の判定に
  // 使う。受理前 FIN なしのセッションは pre_accept_fin_accepted_session_ids_
  // に含まれず、かつ 2xx は submit 済みで破棄対象になるため、この記録が
  // 無いと未送信 2xx が送出されてしまう
  int64_t accepting_session_id_ = -1;

  // ストリームとセッションのマッピング
  std::map<int64_t, StreamInfo> stream_info_;

  // shutdown_stream_write 済みのストリーム ID (send_stream_data の no-op 用。
  // ストリーム終了時と close_stream で除去する。Http3Connection の同名
  // メンバーと対称)
  std::set<int64_t> shutdown_stream_ids_;

  // 制御ストリーム ID
  int64_t control_stream_id_ = -1;
  int64_t qpack_encoder_stream_id_ = -1;
  int64_t qpack_decoder_stream_id_ = -1;

  // set_max_client_streams_bidi で設定した累積最大数 (単調増加ガード用。
  // Http3Connection の同名メンバーと対称)
  uint64_t max_client_streams_bidi_ = 0;

  // 接続状態
  bool closed_ = false;

  // 対向 SETTINGS の受信状態 (draft-17 Section 3.1)。recv_settings2_cb が
  // 設定し、is_webtransport_ready() が参照する
  bool settings_received_ = false;
  bool peer_wt_enabled_ = false;
  bool peer_enable_connect_protocol_ = false;
  bool peer_h3_datagram_ = false;

  // 対向の単方向ストリームを制御ストリームとして分類済みの ID の集合。
  // 最初の 1 バイトが制御ストリームタイプ (0x00) の場合だけ制御ストリーム
  // として扱う。QPACK (0x01..0x03) や WT 単方向 (0x54) は対象外
  std::set<int64_t> classified_peer_uni_stream_ids_;
  int64_t peer_control_stream_id_ = -1;

  // 制御ストリームの SETTINGS フレームを解釈するための受信バッファ。
  // ストリームタイプ (0x00) を含む。SETTINGS フレームを nghttp3 へ
  // 渡したら空にする
  std::vector<uint8_t> peer_control_buffer_;
  bool peer_settings_observed_ = false;
  // SETTINGS フレームを nghttp3 へ渡し終えたか。以降の制御ストリームの
  // データはそのまま nghttp3 へ渡す
  bool peer_control_forwarded_ = false;

  // 自側の制御ストリームに draft-17 の SETTINGS_WT_ENABLED を追加済みか。
  // nghttp3 は SETTINGS フレームを 1 回の writev_stream で書き出すため、
  // 通常は最初のチャンクで完了する
  bool local_settings_rewritten_ = false;

  // 双方向ストリームのフレーム境界の観測状態。WT_STREAM が最初のフレームか
  // どうかを判定するために使う。ストリーム終了時に破棄する
  struct BidiFrameObserver {
    // 最初のフレームが WT_STREAM だった場合、または不正を検出した場合に
    // 以後の観測を打ち切る
    bool stopped = false;
    // WT_STREAM を最初のフレーム以外で検出した
    bool misplaced = false;
    // 次にフレームヘッダーが始まる絶対オフセット
    uint64_t next_frame_offset = 0;
    // 次に処理するバイトの絶対オフセット
    uint64_t position = 0;
    // 分割到着したフレームヘッダーの蓄積 (最大 16 バイト)
    std::vector<uint8_t> header;
  };
  std::map<int64_t, BidiFrameObserver> bidi_frame_observers_;
};

// Python バインディングを定義
void bind_webtransport_h3(nb::module_& m);

}  // namespace h3
}  // namespace webtransport
