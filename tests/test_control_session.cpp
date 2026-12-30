// ============================================================
// scToLocalDesk | tests/test_control_session.cpp
// ControlSession 纯逻辑用例（多会话第 1 步）：session_id 唯一性、
// 状态机初值/迁移、防重入、close 事件发布。
// 传输用进程内 Mock（不拨真网），挑战应答等重链路不在本步覆盖
// ============================================================
#include <memory>
#include <string>
#include <vector>

#include "doctest.h"

#include "core/interface/itransport.hpp"
#include "core/interface/types.hpp"
#include "core/protocol/tlv.hpp"
#include "foundation/event_bus.hpp"
#include "foundation/logger/console_logger.hpp"
#include "service/alias_service.hpp"
#include "service/control_session.hpp"

namespace {

using namespace sc::localdesk;
using sc::localdesk::foundation::ConsoleLogger;
using sc::localdesk::foundation::EventBus;

/// 进程内传输桩：记录调用与出站帧，回调存根可手动触发
class MockTransport final : public ITransport {
public:
    bool start_server(uint16_t) override {
        return true;
    }
    void connect_client(const std::string& host, uint16_t port) override {
        ++connect_calls;
        last_host = host;
        last_port = port;
    }
    void send_binary(const std::vector<uint8_t>& data) override {
        sent.push_back(data);
    }
    void close() override {
        closed = true;
    }
    void set_message_callback(OnMessageCb cb) override {
        on_message = std::move(cb);
    }
    void set_state_callback(OnStateCb cb) override {
        on_state = std::move(cb);
    }

    int connect_calls{0};
    uint16_t last_port{0};
    std::string last_host;
    bool closed{false};
    std::vector<std::vector<uint8_t>> sent;
    OnMessageCb on_message;
    OnStateCb on_state;
};

/// 会话依赖组：bus/logger/别名表 + Mock 传输工厂
struct Fixture {
    std::shared_ptr<EventBus> bus = std::make_shared<EventBus>();
    std::shared_ptr<ConsoleLogger> logger = std::make_shared<ConsoleLogger>();
    std::shared_ptr<AliasService> aliases =
        std::make_shared<AliasService>(bus, logger);
    std::shared_ptr<MockTransport> transport = std::make_shared<MockTransport>();

    Fixture() {
        DeviceInfo peer;
        peer.alias = "同事A";
        peer.ip = "192.168.1.20";
        peer.port = 8899;
        aliases->upsert_device(peer);  // 心跳注入口（测试免组网）
        DeviceInfo self;
        self.alias = "本机";
        aliases->set_self_alias("本机");
    }

    std::unique_ptr<ControlSession> make() {
        return std::make_unique<ControlSession>(transport, nullptr, aliases,
                                                bus, logger);
    }
};

}  // namespace

// ---------------- session_id 唯一性（多会话并存的前提） ----------------

TEST_CASE("ControlSession 会话 ID 构造生成且互不重复") {
    Fixture fx;
    auto a = fx.make();
    auto b = fx.make();
    CHECK_FALSE(a->session_id().empty());
    CHECK_FALSE(b->session_id().empty());
    CHECK(a->session_id() != b->session_id());
}

// ---------------- 状态机初值 / connect 拒绝路径 ----------------

TEST_CASE("ControlSession 初始 Idle；未知别名 connect 拒绝且不拨号") {
    Fixture fx;
    auto s = fx.make();
    CHECK(s->state() == ControlSession::State::Idle);
    CHECK_FALSE(s->connect("不存在设备", false, ""));
    CHECK(s->state() == ControlSession::State::Idle);  // 拒绝后不迁移
    CHECK(fx.transport->connect_calls == 0);           // 未拨号
}

TEST_CASE("ControlSession connect 成功进入 Connecting；二次发起被拒；close 复位") {
    Fixture fx;
    auto s = fx.make();
    REQUIRE(s->connect("同事A", false, ""));
    CHECK(s->state() == ControlSession::State::Connecting);
    CHECK(fx.transport->connect_calls == 1);
    CHECK(fx.transport->last_host == "192.168.1.20");
    CHECK(fx.transport->last_port == 8899);
    // 防并发二次发起（门面单会话红线之外的本会话兜底）
    CHECK_FALSE(s->connect("同事A", false, ""));
    CHECK(s->state() == ControlSession::State::Connecting);
    // 一键断开：Closing → Idle，且 Evt_SessionClosed 携带本会话 ID
    std::vector<std::string> closed_ids;
    fx.bus->subscribe<Evt_SessionClosed>(
        [&](const Evt_SessionClosed& e) { closed_ids.push_back(e.session_id); });
    s->close(CloseReason::Normal, SessionEndReason::Normal);
    CHECK(s->state() == ControlSession::State::Idle);
    CHECK(s->session_id().empty());  // reset_to_idle 清（与门面口径一致）
    REQUIRE(closed_ids.size() == 1);
    CHECK_FALSE(closed_ids[0].empty());  // 事件先拷后清，ID 不落空
    // 复位后可再次发起（多会话复用前提）
    CHECK(s->connect("同事A", false, ""));
    CHECK(s->state() == ControlSession::State::Connecting);
}

// ---------------- 业务帧鉴权红线（Active 前拒绝） ----------------

TEST_CASE("ControlSession Active 前不发业务帧") {
    Fixture fx;
    auto s = fx.make();
    REQUIRE(s->connect("同事A", false, ""));
    CHECK_FALSE(s->send_business_frame({0x01}));
    CHECK_FALSE(s->send_input_event(protocol::MouseKeyBody{}));
    CHECK_FALSE(s->send_clipboard("hello"));
    CHECK(fx.transport->sent.empty());
}
