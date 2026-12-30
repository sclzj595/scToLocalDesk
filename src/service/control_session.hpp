// ============================================================
// scToLocalDesk | src/service/control_session.hpp
// 控制端出站会话（XShell 式多标签第 1 步）：自 RemoteSessionService
// 抽取的出站链路——拨号/申请/挑战应答/会话加密/键鼠剪贴板画面接收。
// 状态机：Idle ─▶ Connecting（拨号中）─▶ Authing（申请已发，等确认/应答）
//        ─▶ Active（会话中）─▶ Closing ─▶ Idle
// 每实例持有自己的 ITransport（与被控监听传输分离：connect_client 不再
// 顶替 server 连接），会话 ID 构造时生成（hex 随机 16 字节）
// 鉴权红线：Approved 前不发业务帧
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

#include "core/events.hpp"  // SessionEndReason（close 默认参数需完整类型）
#include "core/interface/icrypto.hpp"
#include "core/interface/itransport.hpp"
#include "core/protocol/msg_type.hpp"
#include "foundation/thread_pool.hpp"

namespace sc::localdesk {

class AliasService;
class FileService;
class InputService;

namespace protocol {
struct MouseKeyBody;  ///< 仅引用传参，完整定义在 core/protocol/tlv.hpp
}

using protocol::CloseReason;  ///< 与门面同口径：close 默认参数直用裸名

namespace foundation {
class EventBus;
class ILogger;
class AuditLogger;  ///< 安全审计独立分流（Doc19 §6，audit.log）
}

/// 控制端等确认上限：>对端 30s 看门狗，让其 REJECT 先到
/// （原 RemoteSessionService::kOutboundWaitSec，随出站链路一并迁移）
constexpr int kOutboundWaitSec = 35;

/// 非焦点会话降帧目标（多会话）：焦点切走时被控端降到该 fps 省带宽，
/// 恢复焦点回到 base_fps（设置页 session.fps）
constexpr int kUnfocusedStreamFps = 5;

class ControlSession final {
public:
    /// 出站会话状态机（与门面 SessState 映射：Connecting/Authing→WaitForUser，
    /// Active→Running，Closing→Closing——UI 观测行为保持不变）
    enum class State : int
    {
        Idle = 0,
        Connecting,   ///< 拨号中（REQUEST_CONNECT 未发）
        Authing,      ///< 申请已发，等 Approved/Rejected（含无人值守挑战应答）
        Active,       ///< 会话中（对端已同意）
        Closing,      ///< 收尾中
    };

    /// transport 由装配层工厂按会话新建（每会话独占一条出站连接）
    ControlSession(std::shared_ptr<ITransport> transport,
                   std::shared_ptr<ICrypto> crypto,
                   std::shared_ptr<AliasService> aliases,
                   std::shared_ptr<foundation::EventBus> bus,
                   std::shared_ptr<foundation::ILogger> logger);

    ~ControlSession();

    ControlSession(const ControlSession&) = delete;
    ControlSession& operator=(const ControlSession&) = delete;

    std::string session_id() const;
    State state() const;
    std::string peer_alias() const;

    /// 发起协助：解析别名 → 回环拦截 → 拨号 → 发 REQUEST_CONNECT。
    /// unattended=true 时 password 为设置页输入的访问密码（瞬态，proof 发送后即清）
    bool connect(const std::string& alias, bool unattended,
                 const std::string& password = "");

    /// 一键断开。end_reason：UI 事件语义（对端断开=PeerQuit / 网络错=NetworkError），
    /// close 是本会话 Evt_SessionClosed 唯一发布点（PRD P8 断连通知收敛）
    void close(CloseReason reason = CloseReason::Normal,
               SessionEndReason end_reason = SessionEndReason::Normal);

    /// 会话中发送业务帧（键鼠/剪贴板/文件出站），Active 前全部拒绝（Doc09 §3.1）
    bool send_business_frame(const std::vector<uint8_t>& frame);

    /// 控制端键鼠事件出口（Doc18 §4.4）：MouseKeyBody → MOUSE_KEY 帧
    bool send_input_event(const protocol::MouseKeyBody& mk);

    /// 剪贴板文本同步（PRD P9）：空文本/超限（kClipboardMaxBytes）丢弃
    bool send_clipboard(const std::string& text);

    /// 非焦点降帧（多会话标签页）：UI 焦点切到/切离本会话时调用。
    /// Active 期发 SESSION_CTRL(SetStreamParams, fps)（焦点=base_fps，
    /// 非焦点=5）；非 Active 仅记录，enter_active 时按焦点态补发
    void set_focused(bool focused);
    /// 会话 fps 基准（门面按设置页 session.fps 注入；焦点恢复目标值）
    void set_base_fps(int fps) {
        base_fps_.store(fps > 0 ? fps : 15, std::memory_order_relaxed);
    }

    // ---------------- 依赖注入（装配期，首路 connect 前完成） ----------------

    void set_file_service(std::shared_ptr<FileService> files) {
        files_ = std::move(files);
    }
    void set_input_service(std::shared_ptr<InputService> input) {
        input_ = std::move(input);
    }
    /// 审计日志注入（Doc19 §6）：会话起止/剪贴板同步落 audit.log
    void set_audit_logger(foundation::AuditLogger* audit) {
        audit_ = audit;
    }
    /// 自连拦截（PRD 连接黑名单）：IP 属本机集合 且 端口==本机监听端口 →
    /// 拨号前本地拒绝；同机双实例（端口不同）放行保 E2E 回环
    void set_self_ip_checker(
        std::function<bool(const std::string& ip, uint16_t port)> checker) {
        self_ip_checker_ = std::move(checker);
    }

    // ---------------- Transport 回调（IO 线程触发） ----------------

    void on_transport_message(std::shared_ptr<const std::vector<uint8_t>> data);
    void on_transport_state(TransportState st);

private:
    void handle_session_ctrl(const uint8_t* body, size_t len);
    void handle_key_sync(const uint8_t* body, size_t len);  ///< 密钥协商应答（PRD 会话加密）
    void handle_auth_challenge(const uint8_t* body, size_t len);  ///< 收挑战→PBKDF2→回 proof
    void send_request_connect();                                  ///< 连接后发申请
    /// 非焦点降帧出口（SetStreamParams）：Active 期经 send_business_frame
    /// 发送（自取锁）；前置：调用方不持锁
    void send_stream_fps(int fps);
    void enter_active(bool unattended);  ///< 前置：调用方已持锁且 state_ 已迁移
    void reset_to_idle();
    /// 审计事件统一出口（Doc19 §6）：audit_ 为空时仅主日志 Warn 摘要
    void audit_event(const std::string& event, const std::string& result,
                     const std::string& peer_code, const std::string& peer_ip,
                     const std::string& note);
    /// 剪贴板首次同步审计（Doc19 §5 P2）：会话级去重，reset_to_idle 复位
    void audit_clipboard_once();
    /// 武装出站看门狗：发起协助后 kOutboundWaitSec 内未收到 Approved/Rejected
    /// （对端忙/离线/REJECT 丢失）则复位 Idle（2026-10-28 双机实战踩坑）
    void arm_outbound_watchdog(uint64_t my_seq);

    std::shared_ptr<ITransport> transport_;
    std::shared_ptr<ICrypto> crypto_;
    std::shared_ptr<AliasService> aliases_;
    std::shared_ptr<FileService> files_;
    std::shared_ptr<InputService> input_;
    foundation::AuditLogger* audit_{nullptr};
    std::shared_ptr<foundation::EventBus> bus_;
    std::shared_ptr<foundation::ILogger> log_;
    std::function<bool(const std::string&, uint16_t)> self_ip_checker_;  ///< 空=不拦
    uint64_t input_inj_count_{0};  ///< 注入审计抽点计数（单写者）

    // 控制端待发申请上下文（connect 成功后由 Connected 回调消费）
    struct PendingConnect
    {
        std::string alias;
        bool unattended{false};
        std::string password;  ///< 明文瞬态：proof 发送后立即清除（Doc16 §2.4）
        bool valid{false};
    };

    mutable std::mutex mtx_;
    State state_{State::Idle};
    std::string session_id_;          ///< 构造时生成，reset_to_idle 清
    std::string peer_alias_;
    PendingConnect pending_connect_;
    bool read_only_{false};  ///< 对端告知的只读态（Active 期供 UI 徽标；持锁读写）
    // 会话密钥协商（PRD 会话加密）：Active 时生成临时密钥对 + nonce，
    // KEY_SYNC 交换派生 AES-256-GCM 会话密钥；encrypted_ 为收发激活开关
    std::atomic<bool> encrypted_{false};
    std::atomic<bool> clipboard_audit_done_{false};  ///< 首次剪贴板同步已审计
    std::atomic<bool> focused_{true};  ///< 焦点态（多会话非焦点降帧，UI 焦点跟随）
    std::atomic<int> base_fps_{15};    ///< 会话 fps 基准（焦点恢复目标，门面注入）
    std::vector<uint8_t> key_pub_;   ///< 本端 ECDH 裸公钥（64B，持锁读写）
    std::vector<uint8_t> key_nonce_; ///< 本端 16B nonce（持锁读写）

    // 出站看门狗：拨号/等确认期 35s 无果自动复位。代次模型：arm/close/析构
    // 变更 watchdog_seq_ 使旧代次失效；析构 join 线程——门面收割（erase）
    // 时必须等本线程退出，故 join 收敛于本类析构
    std::condition_variable watchdog_cv_;
    uint64_t watchdog_seq_{0};   ///< 当前看门狗代次（持锁变更）
    std::thread watchdog_;       ///< 仅在 arm/close/析构处 join（不持锁）

    // PBKDF2 异步（Doc12 §3 线程池红线）：挑战应答口令派生移交池线程。
    // 声明在成员区末尾——先于其他成员析构，池 join 时任务引用的共享指针
    // 成员仍存活（任务体不解引用 this，仅用按值捕获的共享指针）
    foundation::ThreadPool pbkdf2_pool_{2};
};

}  // namespace sc::localdesk
