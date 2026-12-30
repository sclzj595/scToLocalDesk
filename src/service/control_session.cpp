// ============================================================
// scToLocalDesk | src/service/control_session.cpp
// 控制端出站会话实现：拨号/申请/鉴权/加密协商/业务收发（自
// RemoteSessionService 整体迁移，行为与抽取前一致——仍单会话）
// ============================================================
#include "service/control_session.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <random>
#include <utility>

#include "core/interface/types.hpp"
#include "core/protocol/tlv.hpp"
#include "foundation/event_bus.hpp"
#include "foundation/logger/audit_logger.hpp"
#include "foundation/logger/ilogger.hpp"
#include "service/alias_service.hpp"
#include "service/file_service.hpp"
#include "service/input_service.hpp"
#include "service/session_crypto.hpp"

namespace sc::localdesk {

namespace {

using sc::localdesk::foundation::LogLevel;

int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// 会话 ID：hex 随机 16 字节（32 hex 字符）——foundation 无 uuid 工具，
/// 按约定就地生成；随机源保证多会话并存时全局唯一
std::string make_control_session_id() {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(32, '0');
    for (size_t i = 0; i < out.size(); i += 16) {
        const uint64_t r = rng();
        for (int b = 0; b < 16; ++b) {
            out[i + b] = kHex[(r >> (60 - 4 * b)) & 0xF];
        }
    }
    return out;
}

}  // namespace

ControlSession::ControlSession(std::shared_ptr<ITransport> transport,
                               std::shared_ptr<ICrypto> crypto,
                               std::shared_ptr<AliasService> aliases,
                               std::shared_ptr<foundation::EventBus> bus,
                               std::shared_ptr<foundation::ILogger> logger)
    : transport_(std::move(transport)),
      crypto_(std::move(crypto)),
      aliases_(std::move(aliases)),
      bus_(std::move(bus)),
      log_(std::move(logger)) {
    session_id_ = make_control_session_id();  // 构造即定（多会话并存可区分）
}

ControlSession::~ControlSession() {
    // 看门狗收尾：代次失效 → 唤醒 → 回收线程（不持锁 join）。
    // 门面收割（erase）触发本析构时必须等看门狗线程退出
    {
        std::lock_guard<std::mutex> lk(mtx_);
        ++watchdog_seq_;
    }
    watchdog_cv_.notify_all();
    if (watchdog_.joinable()) {
        watchdog_.join();
    }
}

std::string ControlSession::session_id() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return session_id_;
}

ControlSession::State ControlSession::state() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return state_;
}

std::string ControlSession::peer_alias() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return peer_alias_;
}

// ---------------- 发起协助 ----------------

bool ControlSession::connect(const std::string& alias, bool unattended,
                             const std::string& password) {
    if (aliases_ == nullptr || transport_ == nullptr) {
        return false;
    }
    DeviceInfo peer;
    if (!aliases_->resolve(alias, peer)) {
        SCLD_LOG(log_, LogLevel::Warn, "session", "[alias=" + alias + "] 内网未找到该设备");
        return false;
    }
    // 自连拦截二道防线（别名口径，先于 IP 判定）：连接名=本机（如信任缓存
    // 存了自己的历史垃圾条目）直接拒绝，不依赖 IP/端口推导
    if (alias == aliases_->self_alias()) {
        SCLD_LOG(log_, LogLevel::Warn, "session",
                 "[alias=" + alias + "] 目标为本机别名，拒绝连接");
        Evt_ConnectDenied e;
        e.session_id = session_id_;
        e.device_alias = alias;
        e.reason = "不允许连接本机";
        e.timestamp_us = now_us();
        if (bus_ != nullptr) {
            bus_->publish(e);
        }
        return false;
    }
    // 自连拦截（PRD 连接黑名单）：目标 IP 属本机网卡集合 且 端口=本机监听端口
    // → 本地拒绝不发网络包；同机双实例（端口不同）/虚拟机均放行
    if (self_ip_checker_ && self_ip_checker_(peer.ip, peer.port)) {
        SCLD_LOG(log_, LogLevel::Warn, "session",
                 "[alias=" + alias + "] 目标 " + peer.ip + ":"
                     + std::to_string(peer.port) + " 为本机自身，拒绝连接");
        Evt_ConnectDenied e;
        e.session_id = session_id_;
        e.device_alias = alias;
        e.reason = "不允许连接本机";
        e.timestamp_us = now_us();
        if (bus_ != nullptr) {
            bus_->publish(e);
        }
        return false;
    }
    // 防并发二次发起（门面单会话红线之外的本会话兜底）
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (state_ != State::Idle) {
            return false;
        }
        state_ = State::Connecting;  // 占位：拨号中
        pending_connect_.alias = alias;
        pending_connect_.unattended = unattended;
        pending_connect_.password = password;
        pending_connect_.valid = true;
    }
    transport_->set_message_callback(
        [this](std::shared_ptr<const std::vector<uint8_t>> data) {
            on_transport_message(std::move(data));
        });
    transport_->set_state_callback(
        [this](TransportState st) { on_transport_state(st); });
    transport_->connect_client(peer.ip, peer.port);
    SCLD_LOG(log_, LogLevel::Info, "session",
             "[session_id=" + session_id_ + "][alias=" + alias + "] 发起协助 unattended="
                 + (unattended ? "1" : "0"));
    if (bus_ != nullptr) {
        Evt_ConnectStateChanged e;
        e.session_id = session_id_;
        e.stage = "connecting";
        e.alias = alias;
        e.timestamp_us = now_us();
        bus_->publish(e);
    }
    // 出站看门狗：拨号失败/对端忙/REJECT 丢失 → 35s 复位。
    // 换代次须在锁内，join 旧线程须在锁外（旧线程退出前要抢锁查 pred，
    // 持锁 join = 等自己放锁，死锁）
    uint64_t my_seq = 0;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        ++watchdog_seq_;  // 作废旧代次看门狗
        my_seq = watchdog_seq_;
    }
    arm_outbound_watchdog(my_seq);
    return true;
}

void ControlSession::send_request_connect() {
    PendingConnect pc;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        pc = pending_connect_;
        pending_connect_ = {};
        if (pc.alias.empty()) {
            return;
        }
        if (state_ == State::Connecting) {
            state_ = State::Authing;  // 申请已发：进入等确认段
        }
    }
    peer_alias_ = pc.alias;
    const uint8_t flags = pc.unattended ? protocol::connect_flags::kUnattended : 0x00;
    // PRD P7 状态流转：REQUEST_CONNECT 已发 → 控制端"等待对方确认"（取消可退出）
    if (bus_ != nullptr) {
        Evt_ConnectStateChanged e;
        e.session_id = session_id_;
        e.stage = "wait_confirm";
        e.alias = pc.alias;
        e.timestamp_us = now_us();
        bus_->publish(e);
    }
    // 协议语义：REQUEST_CONNECT.body.alias = 发起方（本机）别名——被控端弹窗
    // 展示"谁在请求"与信任反查 peer_code 都依赖它；发目标别名会让被控端
    // 把自己当请求方（弹窗显示错名 + 信任直连永远反查失败）
    transport_->send_binary(protocol::build_request_connect(
        aliases_->self_alias(), flags, protocol::kProtoVersion));
    // 密码暂存到连接上下文：AUTH_CHALLENGE 到达时派生 proof 后立即清除
    if (pc.unattended && !pc.password.empty()) {
        std::lock_guard<std::mutex> lk(mtx_);
        pending_connect_.alias = pc.alias;
        pending_connect_.password = pc.password;  // 仅留密码供挑战应答
    }
}

// ---------------- 会话内发送 ----------------

bool ControlSession::send_business_frame(const std::vector<uint8_t>& frame) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (state_ != State::Active) {  // 鉴权红线：Active 前不发业务帧
        return false;
    }
    if (transport_ == nullptr) {
        return false;
    }
    if (encrypted_.load(std::memory_order_relaxed)) {
        // 会话加密（PRD）：fail-closed——加密失败宁丢帧不回退明文
        std::vector<uint8_t> cipher;
        if (crypto_ == nullptr || !crypto_->encrypt(frame, cipher)) {
            SCLD_LOG(log_, LogLevel::Error, "session",
                     "[session_id=" + session_id_ + "] 业务帧加密失败，拒发明文");
            return false;
        }
        transport_->send_binary(cipher);
        return true;
    }
    transport_->send_binary(frame);
    return true;
}

bool ControlSession::send_input_event(const protocol::MouseKeyBody& mk) {
    return send_business_frame(protocol::build_mouse_key(mk));
}

bool ControlSession::send_clipboard(const std::string& text) {
    if (text.empty() || text.size() > protocol::kClipboardMaxBytes) {
        return false;
    }
    const bool ok = send_business_frame(protocol::build_clipboard_sync(text));
    if (ok) {
        audit_clipboard_once();  // 会话内首次同步记一条审计（去重）
    }
    return ok;
}

void ControlSession::set_focused(bool focused) {
    focused_.store(focused, std::memory_order_relaxed);
    // Active 才实际发送（send_business_frame 内有红线兜底）；未 Active 仅
    // 记录焦点态，enter_active 时按态补发，降帧语义在会话全程保持
    send_stream_fps(focused ? base_fps_.load(std::memory_order_relaxed)
                            : kUnfocusedStreamFps);
}

void ControlSession::send_stream_fps(int fps) {
    if (fps <= 0) {
        return;
    }
    // 协议帧在锁外构建（send_business_frame 自取锁；不持锁调用是前置）
    (void)send_business_frame(protocol::build_ctrl(
        protocol::CtrlSubType::SetStreamParams, static_cast<uint8_t>(fps)));
}

// ---------------- Transport 回调 ----------------

void ControlSession::on_transport_message(
    std::shared_ptr<const std::vector<uint8_t>> data) {
    // 会话加密（PRD）：协商激活后入站报文一律先解密，
    // fail-closed——解密失败（密钥不一致/被篡改）整帧丢弃
    if (encrypted_.load(std::memory_order_relaxed)) {
        auto plain = std::make_shared<std::vector<uint8_t>>();
        if (crypto_ == nullptr || !crypto_->decrypt(*data, *plain)) {
            SCLD_LOG(log_, LogLevel::Warn, "session",
                     "[session_id=" + session_id_ + "] 报文解密失败，已丢弃");
            return;
        }
        data = plain;
    }
    uint32_t body_len = 0;
    protocol::MsgType type;
    if (!protocol::parse_header(data->data(), data->size(), body_len, type)
        || data->size() < protocol::kHeaderSize + body_len) {
        return;  // 畸形报文丢弃
    }
    const uint8_t* body = data->data() + protocol::kHeaderSize;
    switch (type) {
    case protocol::MsgType::SessionCtrl:
        handle_session_ctrl(body, body_len);
        break;
    case protocol::MsgType::KeySync:
        handle_key_sync(body, body_len);
        break;
    case protocol::MsgType::FileMeta:
    case protocol::MsgType::FileChunk:
    case protocol::MsgType::MouseKey:
    case protocol::MsgType::ClipboardSync:
    case protocol::MsgType::ScreenFrame: {
        std::lock_guard<std::mutex> lk(mtx_);
        if (state_ != State::Active) {
            // 未鉴权业务报文一律丢弃（Doc14 §2.8 安全用例）
            SCLD_LOG(log_, LogLevel::Warn, "session",
                     "[session_id=" + session_id_ + "] 未鉴权业务报文，已丢弃 type="
                         + std::to_string(static_cast<int>(type)));
            return;
        }
    } break;
    default:
        return;
    }

    // Active 态分派（此时已释放锁）
    switch (type) {
    case protocol::MsgType::FileMeta:
        if (files_ != nullptr) {
            files_->on_file_meta(body, body_len);
        }
        break;
    case protocol::MsgType::FileChunk:
        if (files_ != nullptr) {
            (void)files_->on_file_chunk(body, body_len);
        }
        break;
    case protocol::MsgType::MouseKey:
        // 控制端收到即丢弃（理论上不会发）；注入器已注入则按被控口径处理，
        // 注入审计：失败 Warn 即时落盘；成功 100:1 抽点防刷屏
        if (input_ != nullptr) {
            if (input_->handle(body, body_len)) {
                if ((++input_inj_count_ % 100) == 1) {
                    SCLD_LOG(log_, LogLevel::Info, "input",
                             "[session_id=" + session_id_
                                 + "] 键鼠注入中 inj_count="
                                 + std::to_string(input_inj_count_));
                }
            }
            else {
                SCLD_LOG(log_, LogLevel::Warn, "input",
                         "[session_id=" + session_id_ + "] 键鼠注入失败 kind="
                             + std::to_string(static_cast<int>(body[0])));
            }
        }
        break;
    case protocol::MsgType::ClipboardSync: {
        // 双端剪贴板同步（PRD P9）：解析后经事件上抛，平台层写本机剪贴板
        std::string text;
        if (protocol::parse_clipboard_sync(body, body_len, text) && bus_ != nullptr) {
            Evt_ClipboardReceived e;
            e.session_id = session_id_;
            e.text = std::move(text);
            e.timestamp_us = now_us();
            bus_->publish(e);
            audit_clipboard_once();  // 会话内首次同步记一条审计（去重）
        }
        break;
    }
    case protocol::MsgType::ScreenFrame: {
        // 控制端：帧头解析后经事件零拷贝上抛（解码渲染在 platform 层，Doc18 §4.2）
        protocol::ScreenFrameHeader hdr;
        const uint8_t* px = nullptr;
        size_t px_len = 0;
        if (!protocol::parse_screen_frame(body, body_len, hdr, px, px_len)) {
            break;  // 畸形帧丢弃
        }
        // 占位帧（Doc19 §4.2）data 恒空合法；普通帧空 data 仍按畸形丢弃
        const bool placeholder = (hdr.flags & 0x01) != 0;
        if (px == nullptr || (!placeholder && px_len == 0)) {
            break;
        }
        if (bus_ != nullptr) {
            Evt_VideoFrame e;
            e.session_id = session_id_;
            e.payload = std::make_shared<std::vector<uint8_t>>(px, px + px_len);
            e.width = hdr.width;
            e.height = hdr.height;
            e.timestamp_us = hdr.timestamp_us;
            e.flags = hdr.flags;
            bus_->publish(e);
        }
        break;
    }
    default:
        break;
    }
}

void ControlSession::on_transport_state(TransportState st) {
    if (st == TransportState::Connected) {
        // 控制端：连接建立 → 发送 REQUEST_CONNECT（Doc05 §4.1）
        send_request_connect();
    }
    else if (st == TransportState::Error) {
        close(CloseReason::Error, SessionEndReason::NetworkError);
    }
    else if (st == TransportState::Idle) {
        // 对端断开（PRD P8 断连通知）：Active 收尾 + 等确认期复位，
        // 非 Idle 一律发 SessionClosed 供 UI 收连接条/提示
        if (state() != State::Idle) {
            SCLD_LOG(log_, LogLevel::Warn, "session", "对端连接断开，会话复位");
            close(CloseReason::Normal, SessionEndReason::PeerQuit);
        }
    }
}

// ---------------- SESSION_CTRL 处理 ----------------

void ControlSession::handle_key_sync(const uint8_t* body, size_t len) {
    std::vector<uint8_t> peer_pub, peer_nonce;
    if (!protocol::parse_key_sync(body, len, peer_pub, peer_nonce)) {
        SCLD_LOG(log_, LogLevel::Warn, "session", "KEY_SYNC 解析失败，丢弃");
        return;
    }
    std::vector<uint8_t> my_pub, my_nonce;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        // 已协商后拒绝重协商（防会话中途换钥攻击）；仅 Active 态处理
        if (encrypted_.load(std::memory_order_relaxed)
            || state_ != State::Active || crypto_ == nullptr) {
            return;
        }
        my_pub = key_pub_;
        my_nonce = key_nonce_;
    }
    if (my_pub.size() != 64 || my_nonce.size() != 16) {
        return;  // 本端密钥对未就绪（enter_active 初始化失败已降级明文）
    }
    std::vector<uint8_t> secret;
    if (!crypto_->ecdh_shared(peer_pub, secret) || secret.size() != 32) {
        SCLD_LOG(log_, LogLevel::Warn, "session",
                 "[session_id=" + session_id_ + "] ECDH 共享秘密计算失败，本会话保持明文");
        return;
    }
    // nonce 拼接按 控制端→被控端 固定序，控制端取 本端nonce=nc / 对端nonce=ns
    //（Doc 契约见 session_crypto.hpp）
    std::vector<uint8_t> key;
    if (!RemoteSessionCrypto::derive_session_key(*crypto_, secret, my_nonce,
                                                 peer_nonce, key)) {
        SCLD_LOG(log_, LogLevel::Warn, "session",
                 "[session_id=" + session_id_ + "] 会话密钥派生失败，本会话保持明文");
        return;
    }
    // 控制端不回 KEY_SYNC（被控端收到对端 KEY_SYNC 后才明文应答）
    crypto_->set_key(key);
    bool expect = false;
    if (!encrypted_.compare_exchange_strong(expect, true)) {
        return;  // 并发竞态兜底（close 已复位）
    }
    SCLD_LOG(log_, LogLevel::Info, "session",
             "[session_id=" + session_id_ + "] 会话加密已启用 ECDH-P256/AES-256-GCM encrypted=yes");
}

void ControlSession::handle_session_ctrl(const uint8_t* body, size_t len) {
    if (body == nullptr || len == 0) {
        return;
    }
    const auto sub = static_cast<protocol::CtrlSubType>(body[0]);
    switch (sub) {
    case protocol::CtrlSubType::AuthChallenge:
        handle_auth_challenge(body + 1, len - 1);
        break;
    case protocol::CtrlSubType::Approved: {
        // 控制端收到同意：进入 Active。尾随 1B 附加（0=可控制 1=只读）——
        // 旧被控端单字节 Approved（无附加）按 0 处理（双向兼容）；
        // 只读=对端未授权键鼠：本地输入照常采集发送（省协议改动），由被控端丢弃
        const bool peer_ro = len > 1 && body[1] != 0;
        std::lock_guard<std::mutex> lk(mtx_);
        read_only_ = peer_ro;
        enter_active(false);
        break;
    }
    case protocol::CtrlSubType::Reject:
        // 控制端收到拒绝：按 reason 提示（Doc13 §3.3）；拒绝属审计日志（Warn 即时落盘）。
        // reason 原始数值随事件上抛，UI 经 friendly_reject 取映射文案（员工视图红线）
        SCLD_LOG(log_, LogLevel::Warn, "session",
                 "对端拒绝 reason=" + std::to_string(static_cast<int>(len > 1 ? body[1] : 0)));
        if (bus_ != nullptr) {
            Evt_ConnectStateChanged e;
            e.session_id = session_id_;
            e.stage = "rejected";
            e.alias = peer_alias_;
            e.reject_reason = len > 1 ? static_cast<int>(body[1]) : 0;
            e.timestamp_us = now_us();
            bus_->publish(e);
        }
        {
            std::lock_guard<std::mutex> lk(mtx_);
            reset_to_idle();
        }
        break;
    case protocol::CtrlSubType::Close:
        close(CloseReason::Normal);  // 对端主动断开（Doc09 §5）
        break;
    case protocol::CtrlSubType::RequestConnect:  // 控制端不应收到（被控端链路）
    case protocol::CtrlSubType::AuthProof:
    case protocol::CtrlSubType::Keepalive:
    default:
        break;
    }
}

void ControlSession::handle_auth_challenge(const uint8_t* body, size_t len) {
    // 控制端：salt(16B)+challenge(16B) → K=PBKDF2(password,salt) → proof=HMAC(challenge,K)
    if (body == nullptr || len < 32 || crypto_ == nullptr) {
        return;
    }
    std::string password;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (state_ == State::Idle) {
            return;
        }
        password = pending_connect_.password;
        pending_connect_.password.clear();  // 瞬态：用后即清（Doc16 §2.4）
    }
    if (password.empty()) {
        return;
    }
    // PBKDF2 10 万迭代移交线程池（Doc12 §3）：传输层回调运行于 UI 主线程，
    // 同步派生会卡界面数百毫秒。入参按值捕获，完成后经线程安全 send 发出
    // （tx_ FIFO + QueuedConnection 排空）；任务体不解引用 this——析构竞态
    // 由共享指针捕获兜底。密码清零后由 lambda 独占持有，发送即销毁
    const std::string salt(reinterpret_cast<const char*>(body), 16);
    const std::string challenge(reinterpret_cast<const char*>(body + 16), 16);
    auto transport = transport_;
    auto crypto = crypto_;
    auto logger = log_;
    const std::string sid = session_id_;
    pbkdf2_pool_.submit([transport, crypto, logger, password, salt,
                         challenge, sid] {
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<uint8_t> key;
        if (!crypto->derive_key(password, salt, key)) {
            SCLD_LOG(logger, LogLevel::Error, "session",
                     "[session_id=" + sid + "] 无人值守口令派生失败");
            return;
        }
        std::vector<uint8_t> proof;
        if (!crypto->hmac_sha256(
                std::string(reinterpret_cast<const char*>(key.data()), key.size()),
                challenge, proof)) {
            return;
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        SCLD_LOG(logger, LogLevel::Info, "session",
                 "[session_id=" + sid + "] 无人值守 proof 已计算 PBKDF2="
                     + std::to_string(ms) + "ms 异步=1");
        if (transport != nullptr) {
            transport->send_binary(protocol::build_auth_proof(proof.data()));
        }
    });
}

// ---------------- 审计 ----------------

void ControlSession::audit_event(const std::string& event,
                                 const std::string& result,
                                 const std::string& peer_code,
                                 const std::string& peer_ip,
                                 const std::string& note) {
    // audit.log 全量（七列，Doc19 §6）；主日志 Warn 摘要同步保留
    //（spdlog flush_on(Warn) 即时落盘，现场排障无需换文件）
    if (audit_ != nullptr) {
        audit_->audit(event, result, peer_code, peer_ip, note);
    }
    SCLD_LOG(log_, LogLevel::Warn, "audit",
             event + " result=" + result + " peer=" + (peer_code.empty() ? "-" : peer_code)
                 + " ip=" + (peer_ip.empty() ? "-" : peer_ip) + " " + note);
}

void ControlSession::audit_clipboard_once() {
    if (clipboard_audit_done_.exchange(true)) {
        return;  // 已记过：后续同步不刷屏
    }
    audit_event("ClipboardSync", "OK", "", "", "剪贴板同步开启");
}

// ---------------- 状态迁移 ----------------

void ControlSession::enter_active(bool unattended) {
    // 前置：调用方已持锁且 state_ 已迁移
    state_ = State::Active;
    // 会话开始审计（Doc19 §6）
    audit_event("SessionStart", "OK", "", "", unattended ? "无人值守接入" : "人工确认接入");
    // 会话密钥协商（PRD 会话加密）：生成 ECDH 临时密钥对 + 16B nonce。
    // 控制端立即发 KEY_SYNC（此刻仍明文）；被控端等对端 KEY_SYNC 到达后
    // 明文应答再激活加密。失败降级明文并 Warn 审计
    if (crypto_ != nullptr) {
        std::vector<uint8_t> pub;
        if (crypto_->ecdh_keygen(pub) && pub.size() == 64) {
            static thread_local std::mt19937_64 rng{std::random_device{}()};
            std::vector<uint8_t> nonce(16);
            for (size_t i = 0; i < nonce.size(); i += 8) {
                const uint64_t r = rng();
                std::memcpy(nonce.data() + i, &r, std::min<size_t>(8, nonce.size() - i));
            }
            key_pub_ = pub;
            key_nonce_ = nonce;
            if (transport_ != nullptr) {
                transport_->send_binary(
                    protocol::build_key_sync(pub.data(), nonce.data()));
            }
        }
        else {
            SCLD_LOG(log_, LogLevel::Warn, "session",
                     "[session_id=" + session_id_ + "] 密钥协商初始化失败，本会话降级明文传输");
        }
    }
    // 非焦点降帧初始同步（多会话）：会话建立即按当前焦点态告知被控端 fps
    // 目标（未焦点=5 省带宽）；此刻尚未激活加密，与 KEY_SYNC 同为明文序发
    if (transport_ != nullptr) {
        const int fps = focused_.load(std::memory_order_relaxed)
            ? base_fps_.load(std::memory_order_relaxed)
            : kUnfocusedStreamFps;
        if (fps > 0) {
            transport_->send_binary(protocol::build_ctrl(
                protocol::CtrlSubType::SetStreamParams,
                static_cast<uint8_t>(fps)));
        }
    }
    // 文件事件来源名（Evt_FileMetaReceived.device_alias 弹窗展示，Doc18 §5）
    if (files_ != nullptr) {
        files_->set_peer_alias(peer_alias_);
    }
    // 只读模式（对端告知值）：控制端本地输入照常采集发送，由被控端丢弃；
    // set_read_only 为 atomic store，持锁调用安全
    if (input_ != nullptr) {
        input_->set_read_only(read_only_);
    }
    const int64_t ts = now_us();
    if (bus_ != nullptr) {
        Evt_SessionStart e;
        e.session_id = session_id_;
        e.device_alias = peer_alias_;
        e.unattended = unattended;
        e.read_only = read_only_;  // 控制端徽标数据源
        e.timestamp_us = ts;
        bus_->publish(e);
    }
    SCLD_LOG(log_, LogLevel::Info, "session",
             "[session_id=" + session_id_ + "][alias=" + peer_alias_
                 + "] 会话建立 unattended=" + (unattended ? "1" : "0"));
    // 无人值守自动同意：额外发审计事件（Doc16 §2.5；控制端链路恒 false，
    // 保留分支与门面结构对齐）
    if (unattended && bus_ != nullptr) {
        Evt_UnattendedLogin u;
        u.session_id = session_id_;
        u.device_alias = peer_alias_;
        u.started_at_us = ts;
        bus_->publish(u);
        SCLD_LOG(log_, LogLevel::Warn, "audit",
                 "[session_id=" + session_id_ + "][alias=" + peer_alias_
                     + "] 无人值守接入（密码校验通过，自动同意）");
    }
}

void ControlSession::reset_to_idle() {
    // 资源回收红线（Doc09 §5）：停文件管线。
    // stop() 仅置位+关队列（非阻塞），持锁/不持锁调用均安全
    if (files_ != nullptr) {
        files_->stop_all();
        files_->set_peer_alias("");  // 清来源名，防下次会话前残留
    }
    state_ = State::Idle;
    read_only_ = false;  // 只读态复位（下次会话重新按对端告知）
    clipboard_audit_done_.store(false);  // 剪贴板首次同步审计随会话复位
    // 会话加密复位（PRD）：清会话密钥与协商上下文，下次会话重新协商
    encrypted_.store(false, std::memory_order_relaxed);
    if (crypto_ != nullptr) {
        crypto_->set_key({});
    }
    key_pub_.clear();
    key_nonce_.clear();
    peer_alias_.clear();
    pending_connect_ = {};
    session_id_.clear();
}

void ControlSession::close(CloseReason reason, SessionEndReason end_reason) {
    std::string sid;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (state_ == State::Idle) {
            return;
        }
        state_ = State::Closing;
        sid = session_id_;  // reset_to_idle 会清，事件先拷
        ++watchdog_seq_;    // 看门狗失效（唤醒即退，析构 join 不阻塞）
        // 会话结束审计（Doc19 §6）：reset_to_idle 清缓存前取列值
        audit_event("SessionEnd", "OK", "", "",
                    "close_reason=" + std::to_string(static_cast<int>(reason)));
    }
    watchdog_cv_.notify_all();
    if (transport_ != nullptr) {
        transport_->send_binary(protocol::build_close(reason));
        transport_->disconnect_peer();  // PRD P8：断链防僵尸连接
    }
    reset_to_idle();
    // 审计类事件 Warn 即时落盘（spdlog flush_on(Warn)，Info 强杀丢缓冲）
    SCLD_LOG(log_, LogLevel::Warn, "session",
             "会话关闭 reason=" + std::to_string(static_cast<int>(reason)));
    // Evt_SessionClosed 唯一发布点（PRD P8）：主动断开/对端断开/网络错误
    // 全部经此，UI（连接条收起/页面切回/托盘复位）单一消费
    if (bus_ != nullptr) {
        Evt_SessionClosed e;
        e.session_id = sid;
        e.reason = end_reason;
        e.timestamp_us = now_us();
        bus_->publish(e);
    }
}

// ---------------- 出站看门狗 ----------------

void ControlSession::arm_outbound_watchdog(uint64_t my_seq) {
    // 前置：调用方不持锁。代次已由调用方在锁内递增，旧看门狗 pred 已成立，
    // 此处锁外 notify+join 让其自然退出，再拉起新线程
    watchdog_cv_.notify_all();
    if (watchdog_.joinable()) {
        watchdog_.join();
    }
    watchdog_ = std::thread([this, my_seq] {
        std::unique_lock<std::mutex> lk(mtx_);
        // Approved/Rejected/取消/关闭任一发生（seq 变更或离开拨号/等确认段）即退
        const bool consumed = watchdog_cv_.wait_for(
            lk, std::chrono::seconds(kOutboundWaitSec), [this, my_seq] {
                return watchdog_seq_ != my_seq
                    || (state_ != State::Connecting && state_ != State::Authing);
            });
        if (consumed
            || (state_ != State::Connecting && state_ != State::Authing)) {
            return;
        }
        const std::string sid = session_id_;  // reset 前拷，事件携带
        reset_to_idle();  // 持锁调用安全（stop 均非阻塞）
        SCLD_LOG(log_, LogLevel::Warn, "session",
                 "等待对方确认 " + std::to_string(kOutboundWaitSec)
                     + "s 超时（对端忙或离线），连接已取消");
        if (bus_ != nullptr) {
            Evt_ConnectRequestTimeout e;
            e.session_id = sid;
            e.timestamp_us = now_us();
            bus_->publish(e);  // UI 收连接状态条 + 提示
        }
    });
}

}  // namespace sc::localdesk
