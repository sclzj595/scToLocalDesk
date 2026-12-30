// ============================================================
// scToLocalDesk | src/service/remote_session_service.hpp
// 远程会话服务（门面）：被控端监听/鉴权 + 控制端出站会话容器（Doc09）
//   被控端：Idle ─▶ PendingApprove{WaitForUser | WaitForUnattended} ─▶ Running ─▶ Closing ─▶ Idle
//   控制端：出站链路抽取为 ControlSession（多会话第 1 步），本步解锁
//   多会话（XShell 式标签页）：sessions_ 容器按并发上限（默认 8）持多路
//   出站会话；新增按 session_id 的 close/send/focus API 与标签 UI 对接。
//   旧无 id API（close_session/send_input_event 等）保留代理到「最近活动
//   会话」向后兼容（V2 清理）
// 被控端链路：start_listening → REQUEST_CONNECT 到达 → 路由鉴权 → APPROVED/REJECT
// 鉴权红线：APPROVED 前不推画面 / 不收键鼠 / 不收文件
// ============================================================
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/interface/icrypto.hpp"
#include "core/interface/itransport.hpp"
#include "core/protocol/msg_type.hpp"
#include "core/events.hpp"  // SessionEndReason（close_session 默认参数需完整类型，PRD P8）
#include "foundation/thread_pool.hpp"

namespace sc::localdesk {

class IAuthenticator;
class UnattendedPasswordAuthenticator;
class AliasService;
class ControlSession;  ///< 控制端出站会话（多会话第 1 步抽取）
class FileService;
class ScreenStreamService;
class InputService;

namespace foundation {
class EventBus;
class ILogger;
class AuditLogger;  ///< 安全审计独立分流（Doc19 §6，audit.log）
}
class TrustStore;
class BlacklistStore;  ///< 设备黑名单（Doc19 §3.4，与 TrustStore 互斥黑优先）

namespace protocol {
struct RequestConnectBody;
struct MouseKeyBody;
}


/// 人工确认弹窗超时（PRD 确认三件套）：超时自动拒绝，对端收 REJECT(Timeout)
constexpr int kConfirmTimeoutSec = 30;
// kOutboundWaitSec（控制端等确认上限）随出站链路迁移至 control_session.hpp

// 协议枚举直接以短名暴露给服务层
using protocol::CloseReason;
using protocol::RejectReason;

class RemoteSessionService final {
public:
    /// 会话状态（Doc09 §2）
    enum class SessState : int
    {
        Idle = 0,
        WaitForUser,        ///< 人工模式：等 ConfirmDialog
        WaitForUnattended,  ///< 无人值守：挑战已发，等 PROOF
        Running,
        Closing,
    };

    /// 本端角色（同一 EXE 二合一：被控监听即 Controlled，主动发起即 Controller）
    enum class Role : int
    {
        Controlled = 0,
        Controller = 1,
    };

    RemoteSessionService(std::shared_ptr<ITransport> transport,
                         std::shared_ptr<IAuthenticator> manual_auth,
                         std::shared_ptr<UnattendedPasswordAuthenticator> unattended_auth,
                         std::shared_ptr<ICrypto> crypto,
                         std::shared_ptr<AliasService> aliases,
                         std::shared_ptr<foundation::EventBus> bus,
                         std::shared_ptr<foundation::ILogger> logger);

    ~RemoteSessionService();

    // ---------------- 被控端 ----------------

    /// 启动 WebSocket 监听并接管 Transport 回调（Doc09 §2）
    bool start_listening(uint16_t port);
    void stop_listening();

    // ---------------- 控制端 ----------------

    /// 发起协助：解析别名 → 连接 → 发 REQUEST_CONNECT
    /// unattended=true 时 password 为设置页输入的访问密码（瞬态，proof 发送后即清）
    bool connect_to_peer(const std::string& alias, bool unattended,                                       const std::string& password = "");

    // ---------------- UI 回调（人工确认弹窗，Doc13 §3.1） ----------------

    /// 弹窗点【同意】；read_only=被控端未授权键鼠（审批弹窗勾选态取反），
    /// 经 Approved 附加字节告知控制端显示只读徽标，Running 期丢弃键鼠注入
    void approve(bool read_only = false);
    void reject(RejectReason reason = RejectReason::ManualDenied);

    // ---------------- 会话内 ----------------

    /// 一键断开（被控悬浮按钮 / 控制端关闭，均走此入口）。
    /// end_reason：UI 事件语义（对端断开=PeerQuit / 网络错=NetworkError），
    /// close_session 是 Evt_SessionClosed 唯一发布点（PRD P8 断连通知收敛）
    void close_session(CloseReason reason = CloseReason::Normal,
                       SessionEndReason end_reason = SessionEndReason::Normal);

    /// 会话中发送业务帧（画面/键鼠/文件），Running 前全部拒绝（Doc09 §3.1）
    bool send_business_frame(const std::vector<uint8_t>& frame);

    /// 控制端键鼠事件出口（Doc18 §4.4）：MouseKeyBody → MOUSE_KEY 帧，Running 红线内
    bool send_input_event(const protocol::MouseKeyBody& mk);

    /// 剪贴板文本同步（PRD P9）：本机剪贴板变化 → CLIPBOARD_SYNC 帧，
    /// Running 红线内；空文本/超限（kClipboardMaxBytes）丢弃
    bool send_clipboard(const std::string& text);

    void set_file_service(std::shared_ptr<FileService> files);
    void set_stream_service(std::shared_ptr<ScreenStreamService> stream);
    void set_input_service(std::shared_ptr<InputService> input);
    /// 信任缓存注入（Doc18 §3.2）：被控端对已记忆设备免人工确认直连；
    /// 可空（未注入则全部请求走人工确认）
    void set_trust_store(TrustStore* ts) {
        trust_ = ts;
    }

    /// 黑名单注入（Doc19 §3.4）：被控端入站 REQUEST_CONNECT 命中即静默
    /// 丢弃——不弹窗、不回 REJECT（不向拉黑方暴露存在性），仅审计。
    /// 可空（未注入则不过滤）。黑优先：先查黑再查白
    void set_blacklist(BlacklistStore* bl) {
        blacklist_ = bl;
    }

    /// 审计日志注入（Doc19 §6）：入站请求/审批/信任直通/黑名单命中/
    /// 会话起止七列格式落 audit.log。可空（未注入则仅主日志 Warn）
    void set_audit_logger(foundation::AuditLogger* audit) {
        audit_ = audit;
    }

    /// 锁屏探测注入（Doc19 §1.3，P0 锁屏自动拒）：平台实现注入
    ///（win32 OpenInputDesktop / linux D-Bus ScreenSaver）。
    /// 锁屏期间入站请求自动拒绝（含信任直通——防无人监督悄悄接入）；
    /// 无人值守密码链路豁免（StartChallenge 本就是无人值守设计）。
    /// 可空（未注入则不做锁屏判定）
    void set_lock_checker(std::function<bool()> lc) {
        lock_checker_ = std::move(lc);
    }

    /// 自连拦截（PRD 连接黑名单）：注入本机判定回调（IP 属本机集合 且 端口==本机监听端口）；
    /// connect_to_peer 拨号前比对，命中即本地拒绝不发网络包。
    /// 双实例同机（端口不同）不算自连，放行保 E2E 回环
    void set_self_ip_checker(
        std::function<bool(const std::string& ip, uint16_t port)> checker) {
        self_ip_checker_ = std::move(checker);
    }

    /// 主线程回投（PBKDF2 异步收尾用）：服务层 Qt-free，投递能力由装配层注入
    /// （main.cpp 经 QMetaObject::invokeMethod(qApp)）。未注入时异步完成同步兜底
    /// （单测/headless）。校验后的状态迁移/事件发布必须在主线程——bus 订阅方
    /// 含 Qt 模型，非全线程安全
    void set_main_poster(std::function<void(std::function<void()>)> poster) {
        main_poster_ = std::move(poster);
    }

    /// 出站传输工厂注入（多会话第 1 步）：connect_to_peer 时按会话新建
    /// ITransport（Qt 装配层注入 WsTransport 构造器；须在 UI 线程调用）
    void set_transport_factory(std::function<std::shared_ptr<ITransport>()> factory) {
        transport_factory_ = std::move(factory);
    }

    /// 应用设置页推流参数（Doc17 session.fps / session.jpeg_quality）
    void set_stream_params(int fps, int quality);

    SessState state() const;
    std::string session_id() const;

    // ---------------- Transport 回调（IO 线程触发） ----------------

    void on_transport_message(std::shared_ptr<const std::vector<uint8_t>> data);
    void on_transport_state(TransportState st);

private:
    void handle_session_ctrl(const uint8_t* body, size_t len);
    void handle_key_sync(const uint8_t* body, size_t len);  ///< 密钥协商应答（PRD 会话加密）
    void finish_auth_proof(bool ok, const std::string& challenge);  ///< 校验完成回投（仅主线程）
    void handle_request_connect(const protocol::RequestConnectBody& req);
    void handle_auth_proof(const uint8_t* body, size_t len);       ///< 被控端收证明
    void enter_running(bool unattended);
    void reset_to_idle();
    void publish_request_event(const std::string& peer_alias, bool auto_approved);
    /// 审计事件统一出口（Doc19 §6）：audit_ 为空时仅主日志 Warn 摘要，
    /// 注入后 audit.log 七列全量落盘（线程安全，可锁内调用）
    void audit_event(const std::string& event, const std::string& result,
                     const std::string& peer_code, const std::string& peer_ip,
                     const std::string& note);
    /// 剪贴板首次同步审计（Doc19 §5 P2）：会话内收/发首帧 CLIPBOARD_SYNC 记
    /// 一条（note=剪贴板同步开启），后续不刷屏；reset_to_idle 复位
    void audit_clipboard_once();
    /// 武装确认看门狗（PRD 确认三件套）：kConfirmTimeoutSec 内弹窗未消费
    /// 则自动拒绝。前置：调用方不持锁（内部 join 旧线程需让路）
    void arm_confirm_watchdog(uint64_t my_seq);

    // ---------------- 控制端出站会话容器（多会话第 1 步） ----------------

    /// 活动出站会话（首个非 Idle）；无则空。只查不收割——收割仅在门面
    /// 入口（connect_to_peer/close_session）进行，避免在会话自身调用栈上
    /// 析构对象
    std::shared_ptr<ControlSession> active_control_session() const;
    /// 收割已结束（Idle）出站会话：erase 触发 ControlSession 析构（内部
    /// join 看门狗线程）。仅可在门面入口（UI 线程）调用
    void sweep_finished_sessions();
    /// 是否存在活动（非 Idle）出站会话（前置：调用方已持 mtx_）
    bool has_active_control() const;

public:
    /// 控制端取消连接（PRD P7）：拨号/等确认期可取消；Running 不响应
    void cancel_connect();
    /// 最近一次成功发起的目标别名（重连按钮数据源）；无则空
    std::string last_peer() const {
        return last_peer_;
    }
    /// 是否可发起新会话（多会话）：活动出站会话数 < 上限即可发起
    bool can_start_control() const;

    // ---------------- 多会话按 id API（XShell 式标签页） ----------------

    /// 活动出站会话 id 列表（创建序；非 Idle 均算，含 Closing）
    std::vector<std::string> active_control_ids() const;
    /// 按 id 查会话（容器内未收割会话，含已 Idle 待收割）；无则空
    std::shared_ptr<ControlSession> session_by_id(const std::string& id) const;
    /// 别名是否已有在途（非 Idle）会话——防重复开同设备（对方正忙式提示）
    bool has_active_session_for(const std::string& alias) const;
    /// 按 id 断开指定会话（标签 ✕）；无此会话返回 false。
    /// Evt_SessionClosed 由 ControlSession 发布（PRD P8 口径不变）
    bool close_session_by_id(const std::string& id,
                             CloseReason reason = CloseReason::Normal,
                             SessionEndReason end_reason = SessionEndReason::Normal);
    /// 按 id 向指定会话发键鼠（标签页画面只向自己的会话发）；无此会话返回 false
    bool send_input_event_to(const std::string& id, const protocol::MouseKeyBody& mk);
    /// 按 id 向指定会话发剪贴板文本；无此会话返回 false
    bool send_clipboard_to(const std::string& id, const std::string& text);
    /// 焦点会话声明（多会话非焦点降帧）：指定会话恢复满帧，其余降帧；
    /// 空 id = 全部降帧（无标签焦点）。Active 期发 SetStreamParams 控制
    void set_focus_session(const std::string& id);
    /// 并发出站会话上限（XShell 式标签页，默认 8）；下限 1
    void set_session_limit(int n) {
        session_limit_ = n < 1 ? 1 : n;
    }
    int session_limit() const {
        return session_limit_;
    }
    /// 一键断开全部出站会话（托盘「断开所有远程会话」）；被控端在途会话照旧
    void close_all_sessions(CloseReason reason = CloseReason::Normal);

    /// 本端是否控制端（画面页空态分流：Controller 等画面 /
    /// Controlled 被控提示）；仅 Running 期有实义，Idle 恒 false
    bool is_controller() const { return role_ == Role::Controller; }

    std::shared_ptr<ITransport> transport_;
    std::shared_ptr<IAuthenticator> manual_auth_;
    std::shared_ptr<UnattendedPasswordAuthenticator> unattended_auth_;
    std::shared_ptr<ICrypto> crypto_;
    std::shared_ptr<AliasService> aliases_;
    std::shared_ptr<FileService> files_;
    std::shared_ptr<ScreenStreamService> stream_;
    std::shared_ptr<InputService> input_;
    uint64_t input_inj_count_{0};  ///< 注入审计抽点计数（RemoteSession 线程，单写者）
    TrustStore* trust_{nullptr};
    BlacklistStore* blacklist_{nullptr};          ///< 黑名单（可空，黑优先过滤）
    foundation::AuditLogger* audit_{nullptr};     ///< 审计分流（可空）
    std::function<bool()> lock_checker_{nullptr}; ///< 锁屏探测（可空）
    std::string peer_code_str_;  ///< 当前对端 9 位码（审计列；持锁写，Idle 清）
    std::string peer_ip_;        ///< 当前对端 IP（审计列；入站时缓存，持锁写）
    std::shared_ptr<foundation::EventBus> bus_;
    std::shared_ptr<foundation::ILogger> log_;

    mutable std::mutex mtx_;
    SessState state_{SessState::Idle};
    Role role_{Role::Controlled};
    int stream_fps_{15};
    int stream_quality_{80};
    std::string session_id_;
    std::string peer_alias_;
    std::string pending_challenge_;   ///< 被控端已签发挑战 hex
    bool listening_{false};
    bool read_only_{false};  ///< 只读模式（被控端审批决定；Running 期推给 input_，
                             ///  控制端则为对端告知值供 UI 徽标；持锁读写，Idle 清）
    std::atomic<int64_t> session_seq_{0};
    std::function<bool(const std::string&, uint16_t)> self_ip_checker_;  ///< 自连拦截判定（空=不拦）
    std::string last_peer_;  ///< 最近发起目标（重连用；连接期赋值）

    // 控制端出站会话容器（多会话第 1 步）：connect_to_peer 时创建，本步
    // 仍限 1 路（非空即拒绝新发起，保持现状语义）；已结束会话在门面入口收割
    std::vector<std::shared_ptr<ControlSession>> sessions_;
    /// 出站传输工厂（装配层注入）：每路 ControlSession 独占一条出站连接，
    /// 与被控监听传输分离（connect_client 不再顶替 server 连接）。
    /// 未注入则 connect_to_peer 拒绝发起（headless/单测无出站诉求）
    std::function<std::shared_ptr<ITransport>()> transport_factory_;

    // 会话密钥协商（PRD 会话加密）：Running 时生成临时密钥对 + nonce，
    // KEY_SYNC 交换派生 AES-256-GCM 会话密钥；encrypted_ 为收发激活开关
    std::atomic<bool> encrypted_{false};
    std::atomic<bool> clipboard_audit_done_{false};  ///< 首次剪贴板同步已审计（收发共用，会话级去重）
    std::vector<uint8_t> key_pub_;   ///< 本端 ECDH 裸公钥（64B，持锁读写）
    std::vector<uint8_t> key_nonce_; ///< 本端 16B nonce（持锁读写）

    // 确认看门狗（PRD 确认三件套）：WaitForUser 期间 30s 无响应自动拒。
    // 代次模型：每次进入 WaitForUser 分配新 seq；approve/reject/析构使旧代次
    // 失效（seq 变化），看门狗醒来即退——同机双实例/复用连接均无串话窗口
    std::condition_variable confirm_cv_;
    uint64_t confirm_seq_{0};       ///< 当前弹窗代次（持锁变更）
    std::thread confirm_watchdog_;  ///< 仅在 arm/析构处 join（不持锁）

    // PBKDF2 异步（Doc12 §3 线程池红线）：口令派生/校验移交池线程，
    // 传输层回调（UI 主线程）不再阻塞数百毫秒。完成经 main_poster_ 回投
    // 主线程做状态迁移（未注入则同步兜底）。声明在成员区末尾——先于其他
    // 成员析构，池 join 时任务引用的共享指针成员仍存活
    std::function<void(std::function<void()>)> main_poster_;  ///< 异步完成回投主线程
    foundation::ThreadPool pbkdf2_pool_{2};  ///< 口令派生/校验专用（CPU 密集 2 线程足矣）
    bool auth_in_flight_{false};  ///< 无人值守校验在途（持锁，吞窗口内重复 PROOF）
};

}  // namespace sc::localdesk
