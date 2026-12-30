// ============================================================
// scToLocalDesk | src/ui/qwidget/widgets_main.cpp
// QWidget 对照版入口（Doc13 §13.2）：与 QML 版同套视觉规范
// P1.4：发现栈（EventBus+AliasService+UdpDiscovery）+ IdService 本机卡
// ============================================================
#ifdef SCLD_QT_APP
    #ifdef SCLD_QT_WIDGETS_UI

        #include <QAbstractButton>
        #include <QApplication>
        #include <QCheckBox>
        #include <QClipboard>
        #include <QCoreApplication>
        #include <QFile>
        #include <QFileInfo>
        #include <QMessageBox>
        #include <QPointer>
        #include <QPushButton>
        #include <QRandomGenerator>
        #include <QTimer>
        #include <QLocale>
        #include <QTranslator>

        #include "foundation/config_parser.hpp"
        #include "foundation/event_bus.hpp"
        #include "foundation/logger/file_logger.hpp"
        #include "foundation/thread_pool.hpp"
        #include "core/auth/manual_confirm_authenticator.hpp"
        #include "core/auth/unattended_authenticator.hpp"
        #include "core/events.hpp"
        #include "implement/capture/gdi_capture.hpp"
        #include "implement/crypto/crypto_factory.hpp"
        #include "implement/encoder/raw_encoder.hpp"
#if SCLD_HAS_FFMPEG
        #include "implement/encoder/ffmpeg_encoder.hpp"
#endif
        #include "implement/transport/ws_transport.hpp"
        #include "platform/qt_adapter/qt_udp_discovery.hpp"
        #include "platform/qt_adapter/qt_event_bridge.hpp"
        #include "platform/qt_adapter/single_instance_guard.hpp"
        #include "platform/qt_adapter/video_pipeline.hpp"
        #include "platform/win32/crash_reporter.hpp"
        #include "platform/win32/input_blocker.hpp"
        #include "platform/win32/session_lock.hpp"
        #include "platform/win32/system_info.hpp"
        #include "service/alias_service.hpp"
        #include "service/app_config.hpp"
        #include "service/blacklist_store.hpp"
        #include "service/file_service.hpp"
        #include "service/id_service.hpp"
        #include "service/input_service.hpp"
        #include "service/remote_session_service.hpp"
        #include "service/screen_stream_service.hpp"
        #include "service/trust_store.hpp"

        #include "foundation/logger/audit_logger.hpp"

        #include "platform/qt_adapter/qt_tray.hpp"
        #include "platform/qt_adapter/watermark_painter.hpp"
        #include "ui/qwidget/glass_theme.h"
        #include "ui/qwidget/main_window.h"
        #include "ui/qwidget/pages/pages.h"
        #include "ui/qwidget/popups/glass_dialog.hpp"

        #include <QMetaObject>

namespace {
// 弹窗门面（sc::localdesk::ui::GlassDialog）在本文件以短名调用；
// 别名仅引入这一个名字，不污染全局
namespace GlassDialog = sc::localdesk::ui::GlassDialog;

sc::localdesk::foundation::LogLevel parse_log_level(const std::string& s) {
    using sc::localdesk::foundation::LogLevel;
    if (s == "debug") return LogLevel::Debug;
    if (s == "warn") return sc::localdesk::foundation::LogLevel::Warn;
    if (s == "error") return LogLevel::Error;
    if (s == "trace") return LogLevel::Trace;
    return sc::localdesk::foundation::LogLevel::Info;  // 缺省/非法回退（与 QML 版 main 同口径）
}
}  // namespace

int main(int argc, char* argv[]) {
    QApplication app(argc, argv);

    // 崩溃捕获（Doc18 §6.2）：exe 旁 dumps/，越早装越好
    sc::localdesk::platform::CrashReporter::install(
        QCoreApplication::applicationDirPath().toStdWString() + L"\\dumps");
    if (qEnvironmentVariable("SCLD_CRASH_TEST") == "1") {
        sc::localdesk::platform::CrashReporter::crash_for_test();
    }

    // 配置加载（Doc17：exe 旁 config.ini，缺失则默认值落盘；Doc18 §3.3 设置页生命周期）
    sc::localdesk::foundation::IniConfig ini(
        QCoreApplication::applicationDirPath().toStdWString() + L"\\config.ini");
    sc::localdesk::AppConfig cfg;
    if (!ini.load()) {
        cfg.save(ini);
        (void)ini.save();
    }
    else {
        cfg.load(ini);
    }

    // 单实例锁（Doc19 §6.4 两档）：per_exe（默认）= exe 名作 key，与 QML 版互不排斥；
    // global = 产品语义，key 固定 scToLocalDesk.app，QML/Widgets/headless 互斥，
    // 二次启动（含跨 exe）唤起首实例主窗后退出
    sc::localdesk::platform::SingleInstanceGuard guard;
    const QString si_key = cfg.single_instance == "global"
        ? QStringLiteral("scToLocalDesk.app")
        : QFileInfo(QApplication::applicationFilePath()).fileName();
    if (!guard.acquire(si_key)) {
        return 0;   // 已有实例：唤起请求已投递
    }

    // 语言装载（i18n Doc18 §7.3）：config [general] language（auto|zh|en），
    // auto = 系统 locale zh → 中文，否则英文；en 时挂 .qm。
    // 必须在任何 UI 构造/tr 调用之前执行（本处位于配置读取之后、装配之前）
    static QTranslator app_translator;  // 生命周期活到 app 结束（main 返回才析构）
    {
        const QString lang = QString::fromStdString(cfg.language);
        const QString resolved =
            (lang == QLatin1String("auto") || lang.isEmpty())
                ? (QLocale::system().name().startsWith(QLatin1String("zh"))
                       ? QStringLiteral("zh")
                       : QStringLiteral("en"))
                : lang;
        if (resolved == QLatin1String("en")
            && app_translator.load(QStringLiteral(":/i18n/scToLocalDesk_en.qm"))) {
            QCoreApplication::installTranslator(&app_translator);
        }
    }

    // 日志：exe 旁 logs/（兜底 FileLogger，5MB×5；与 QML 版口径一致）
    const std::filesystem::path log_file =
        std::filesystem::path(QCoreApplication::applicationDirPath().toStdU16String())
        / "logs" / "scToLocalDeskWidgets.log";
    auto logger = std::make_shared<sc::localdesk::foundation::FileLogger>(
        log_file, 5 * 1024 * 1024, 5, true);
    logger->set_level(parse_log_level(cfg.log_level));

    // 机器身份（P1.1）：连接码派生 + 连接名
    const sc::localdesk::platform::SystemInfo sys =
        sc::localdesk::platform::query_system_info();
    const sc::localdesk::IdService id_service(sys.hostname, sys.username, sys.mac,
                                              QCoreApplication::applicationDirPath()
                                                  .toStdString());
    if (sys.mac.empty()) {
        SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Warn, "id",
                 "未发现在线非虚拟网卡，指纹缺 MAC 项（连接码弱化）");
    }
    SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Info, "id",
             "self_code=" + id_service.self_code()
                 + " self_name=" + id_service.self_name());

    // 信任缓存：exe 旁 trust.json（Doc18 §3.2，确认弹窗勾选记忆落盘）
    sc::localdesk::TrustStore trust_store(
        QCoreApplication::applicationDirPath().toStdWString() + L"\\trust.json",
        logger.get());

    // 黑名单（Doc19 §3.4，P0）：exe 旁 blacklist.json，入站命中静默丢弃
    sc::localdesk::BlacklistStore blacklist_store(
        QCoreApplication::applicationDirPath().toStdWString() + L"\\blacklist.json",
        logger.get());

    // 审计分流（Doc19 §6，P0）：logs/audit.log 独立文件，七列固定格式
    // （时间|本机码|对端码|事件|结果|IP|备注），连接/审批/黑名单/会话起止全量
    sc::localdesk::foundation::AuditLogger audit_logger(
        QCoreApplication::applicationDirPath().toStdWString() + L"\\logs\\audit.log",
        id_service.self_code());
    trust_store.set_audit_logger(&audit_logger);  // 信任变更落 audit.log（Doc19 §6）

    // 发现栈（Doc18 §3.4）：组播心跳 → AliasService 在线表 → 设备页快照对账
    auto bus = std::make_shared<sc::localdesk::foundation::EventBus>();
    auto aliases = std::make_shared<sc::localdesk::AliasService>(bus, logger);
    aliases->set_self_alias(cfg.alias);  // 本机自滤（Doc07 §5），漏掉则回环心跳入列表
    // 静态映射（Doc07 §7）：组播不可达场景的跨机直连表
    if (!cfg.static_map.empty()) {
        const auto statics = sc::localdesk::parse_static_map(cfg.static_map);
        if (!statics.empty()) {
            aliases->set_static_map(statics);
            SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Info, "discovery",
                     "静态映射已加载 n=" + std::to_string(statics.size()));
        }
    }
    sc::localdesk::platform::UdpDiscoveryAdapter::Options opt;
    opt.multicast_addr = cfg.multicast_addr;
    opt.self_alias = cfg.alias;
    opt.ws_port = static_cast<uint16_t>(cfg.ws_port);
    opt.heartbeat_ms = cfg.heartbeat_interval_s * 1000;
    opt.self_code = id_service.code_number();
    opt.log_tag = "discovery.widgets";  // 与 QML 版共用组播组，日志区分实例
    sc::localdesk::platform::UdpDiscoveryAdapter discovery(opt, aliases.get(),
                                                           logger.get());
    // 组播开关（Doc07 §7）：关闭即静态映射模式（仅查表，不发心跳不收组播）
    if (cfg.multicast_enabled) {
        if (!discovery.start()) {
            SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Warn, "discovery",
                     "组播发现启动失败（设备列表将为空，不影响本机功能）");
        }
    }
    else {
        SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Info, "discovery",
                 "组播发现已关闭（静态映射模式，仅查表解析）");
    }

    // 会话栈（Doc18 §4.3，与 QML 版同构）：WS 监听 + 鉴权三路 + 推流/键鼠
    using namespace sc::localdesk;
    auto crypto = make_default_crypto();
    auto transport = std::make_shared<WsTransport>(QStringLiteral("scToLocalDesk"));
    UnattendedSecret secret;
    secret.salt_hex = cfg.unattended_salt;
    secret.key_hex = cfg.unattended_key;
    secret.verify_hash_hex = cfg.unattended_verify_hash;
    auto unattended_auth = std::make_shared<UnattendedPasswordAuthenticator>(
        crypto, secret, cfg.unattended_enabled);
    auto manual_auth = std::make_shared<ManualConfirmAuthenticator>();
    auto sessions = std::make_shared<RemoteSessionService>(
        transport, manual_auth, unattended_auth, crypto, aliases, bus, logger);
    // 出站会话独立传输（多会话第 1 步）：每路 ControlSession 一个 WsTransport，
    // 与被控监听传输分离（connect_client 不再顶替 server 连接）；
    // connect_to_peer 均由 UI 线程触发，工厂在主线程构造满足 Qt 亲和
    sessions->set_transport_factory([] {
        return std::make_shared<WsTransport>(QStringLiteral("scToLocalDesk"));
    });
    // PBKDF2 异步收尾回投主线程（服务层 Qt-free，投递能力装配层注入；
    // 校验后的状态迁移/事件发布必须在主线程——bus 订阅方含 Qt 模型）
    sessions->set_main_poster([](std::function<void()> fn) {
        QMetaObject::invokeMethod(
            qApp, [fn = std::move(fn)] { fn(); }, Qt::QueuedConnection);
    });
    sessions->set_stream_params(cfg.fps, cfg.jpeg_quality);
    sessions->set_trust_store(&trust_store);  // 已信任设备免确认直连（Doc18 §3.2）
    sessions->set_blacklist(&blacklist_store);  // 黑名单命中静默丢弃（Doc19 §3.4）
    sessions->set_audit_logger(&audit_logger);  // 审计分流 audit.log（Doc19 §6）
    sessions->set_lock_checker(
        &sc::localdesk::platform::is_session_locked);  // 锁屏自动拒（Doc19 §1.3）
    // 自连拦截（PRD 连接黑名单）：本机网卡 IP 集合 + 本机监听端口双条件
    const std::vector<std::string> local_ips = sys.ips;
    const uint16_t local_port = static_cast<uint16_t>(cfg.ws_port);
    sessions->set_self_ip_checker(
        [local_ips, local_port](const std::string& ip, uint16_t port) {
            if (port != local_port) {
                return false;  // 同机双实例（端口不同）放行，保 E2E 回环
            }
            for (const auto& own : local_ips) {
                if (own == ip) {
                    return true;
                }
            }
            return false;
        });
    auto stream = std::make_shared<ScreenStreamService>(bus, logger);
#if SCLD_HAS_FFMPEG
    stream->set_source(std::make_shared<GdiCapturer>(),
                       cfg.encoder == "raw" ? std::shared_ptr<IEncoder>(std::make_shared<RawEncoder>())
                                            : std::make_shared<FfmpegEncoder>());
#else
    stream->set_source(std::make_shared<GdiCapturer>(), std::make_shared<RawEncoder>());
#endif
    auto input = std::make_shared<InputService>();
    input->set_injector(make_input_injector());
    sessions->set_stream_service(stream);
    sessions->set_input_service(input);
    // 文件传输栈（Doc18 §5）：分片收发 + 前置确认 + 线程池
    auto pool = std::make_shared<sc::localdesk::foundation::ThreadPool>(4);
    auto files = std::make_shared<FileService>(transport, bus, logger);
    files->set_thread_pool(pool);
    files->set_chunk_size(static_cast<uint32_t>(cfg.chunk_size_kb));
    files->set_confirm_enabled(cfg.confirm_before_transfer);
    files->set_safe_path(cfg.file_safe_path);
    files->set_overwrite_policy(cfg.overwrite);
    files->set_block_executable(cfg.block_executable);  // 可执行拦截（Doc19 §5）
    files->set_max_parallel(cfg.max_parallel);  // 出站并行上限（Doc19 §5 P2）
    files->set_save_dir(cfg.save_path.empty()
                            ? (QCoreApplication::applicationDirPath().toStdString()
                               + "/received")
                            : cfg.save_path);
    sessions->set_file_service(files);
    const bool listening = sessions->start_listening(static_cast<uint16_t>(cfg.ws_port));
    if (!listening) {
        SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Warn, "session",
                 "被控监听失败 port=" + std::to_string(cfg.ws_port));
    }

    // 剪贴板/设置轻量桥（Doc19 §5 P2，与 QML 版同一实现）。Widgets 版无常驻
    // 桥，此处挂实例做剪贴板监视 + 配置读写 + 手动添加对端入口（Doc19 §6.3）；
    // 须活到 app.exec() 退出（EventBus 订阅持 this 裸指针），故声明在 main 作用域
    sc::localdesk::platform::QtEventBridge clip_bridge;
    clip_bridge.init(bus.get(), aliases.get(), sessions.get(), files.get(),
                     logger.get());
    clip_bridge.set_config_store(&ini, &cfg);
    clip_bridge.set_discovery(&discovery);  // 手动添加对端立即注入（Doc19 §6.3）
    clip_bridge.start_clipboard_monitor();

    // 手动对端（Doc19 §6.3）：跨子网广播不可达场景，配置表装配即注入探活
    if (!cfg.manual_peers.empty()) {
        const auto manuals =
            sc::localdesk::parse_manual_peers(cfg.manual_peers,
                                              static_cast<uint16_t>(cfg.ws_port));
        for (const auto& m : manuals) {
            (void)discovery.add_manual_peer(m.alias, m.ip, m.port);
        }
        SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Info, "discovery",
                 "手动对端已加载 n=" + std::to_string(manuals.size()));
    }

    // 全局 QSS 一次性挂载（主题切换时重建，Doc13 §7）
    app.setStyleSheet(sc::localdesk::ui::GlassTheme::instance().buildQss());

    sc::localdesk::ui::MainWindow win;

    // 端口占用 UI 提示（Doc18 风险清单 P1）：非模态弹窗带具体端口与改法，
    // 不阻塞装配；主线程投递（start_listening 在装配线程）
    if (!listening) {
        const int bad_port = cfg.ws_port;
        QMetaObject::invokeMethod(
            &win,
            [&win, bad_port] {
                GlassDialog::warningNonModalTopmost(
                    &win, QCoreApplication::translate("WidgetsMain", "被控监听失败"),
                    QCoreApplication::translate("WidgetsMain", "会话端口 %1 被占用或无法监听，"
                                   "对方将无法连接本机。\n请在 "
                                   "设置→网络 修改 WS 端口后重启。")
                        .arg(bad_port));
            },
            Qt::QueuedConnection);
    }

    // 自连拦截提示（Evt_ConnectDenied → 主线程弹窗，不发网络包）
    bus->subscribe<Evt_ConnectDenied>([&win, &logger](const Evt_ConnectDenied& e) {
        QMetaObject::invokeMethod(
            &win,
            [&win, &logger, e] {
                SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Warn,
                         "smoke", "connect denied " + e.reason);
                GlassDialog::warning(&win, QCoreApplication::translate("WidgetsMain", "无法发起协助"),
                                     QString::fromStdString(e.reason));
            },
            Qt::QueuedConnection);
    });

    // 入站连接申请 → 主线程确认（暂用 QMessageBox，玻璃化随 P4 UI 专项；
    // SCLD_SMOKE_APPROVE=1 冒烟钩子：自动放行，双实例 E2E 用）
    // PRD 确认三件套：非模态置顶（模态 exec 无法被 30s 超时回调关闭）+
    // 请求方 IP 文案 + 超时信号远程关弹窗
    const bool smoke_approve = qEnvironmentVariable("SCLD_SMOKE_APPROVE") == "1";
    QPointer<QMessageBox> active_confirm;  // 当前确认弹窗（超时自动拒时关闭）
    bus->subscribe<Evt_ConnectRequest>(
        [&win, sessions, smoke_approve, &trust_store, aliases,
         &logger, &active_confirm](const Evt_ConnectRequest& e) {
            QMetaObject::invokeMethod(
                &win,
                [&win, sessions, smoke_approve, &trust_store, aliases, &logger,
                 e, &active_confirm] {
                    if (e.auto_approved) {
                        return;  // 无人值守已放行，无需确认
                    }
                    if (smoke_approve) {
                        SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Info,
                                 "smoke", "auto approve");
                        // 模拟"同意+记住"：在线表反查对端 code 写入信任缓存
                        //（E2E 第二轮免确认直连的前置，Doc18 §3.2）
                        for (const auto& dev : aliases->online_devices()) {
                            if (dev.alias == e.device_alias && dev.code != 0) {
                                trust_store.trust(std::to_string(dev.code),
                                                  e.device_alias);
                                SCLD_LOG(logger,
                                         sc::localdesk::foundation::LogLevel::Info,
                                         "smoke",
                                         "auto trust code="
                                             + std::to_string(dev.code));
                                break;
                            }
                        }
                        sessions->approve();
                        return;
                    }
                    active_confirm = GlassDialog::confirmIncoming(
                        &win, QString::fromStdString(e.peer_ip),
                        // readOnly=弹窗"允许对方键鼠控制"勾选态取反（P1 只读审批）
                        [sessions](bool read_only) { sessions->approve(read_only); },
                        [sessions] { sessions->reject(); });
                },
                Qt::QueuedConnection);
        });
    bus->subscribe<Evt_ConnectRequestTimeout>(
        [&win, &active_confirm](const Evt_ConnectRequestTimeout&) {
            QMetaObject::invokeMethod(
                &win,
                [&win, &active_confirm] {
                    if (active_confirm != nullptr) {
                        active_confirm->close();  // finished(非Yes) → reject() 兜底
                    }
                },
                Qt::QueuedConnection);
        });
    // 别名冲突（PRD P5）：组播发现同别名异 IP 时引导改名
    bus->subscribe<Evt_AliasConflict>(
        [&win, &logger](const Evt_AliasConflict& e) {
            QMetaObject::invokeMethod(
                &win,
                [&win, &logger, e] {
                    SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Warn,
                             "alias", "别名冲突 alias=" + e.device_alias
                                          + " ip=" + e.conflict_ip);
                    GlassDialog::warning(
                        &win, QCoreApplication::translate("WidgetsMain", "别名冲突"),
                        QCoreApplication::translate("WidgetsMain", "检测到其他设备使用别名「%1」（%2），"
                                       "请在设置中修改本机连接名")
                            .arg(QString::fromStdString(e.device_alias),
                                 QString::fromStdString(e.conflict_ip)));
                },
                Qt::QueuedConnection);
        });
    win.setTrustStore(&trust_store);
    win.setBlacklistStore(&blacklist_store);  // 设置页黑名单管理（Doc19 §3.4）
    win.set_config_store(&ini, &cfg);
    win.settingsPage()->set_alias_service(aliases.get());  // 静态映射热生效
    win.setSessionService(sessions.get());  // PRD P7：确认后真正发起拨号
    // 设备列表刷新按钮（Doc02 §5.4）：主动广播一轮心跳，在线表立即更新
    win.set_refresh_devices([&discovery] { discovery.send_heartbeat(); });
    win.show();

    // 被控端知情权（PRD P4）：Widgets 端补托盘——会话状态项 + 一键断开 +
    // 推流水印（"访客别名 · 时间"，60s 刷新；渲染主线程、混合采集线程）
    sc::localdesk::platform::TrayController tray;
    tray.show();
    tray.set_unattended_badge(cfg.unattended_enabled);  // 启动装载（Doc16 §8）
    // 无人值守开关变更 → 托盘徽标热更新（Doc16 §7）
    QObject::connect(
        win.settingsPage(),
        &sc::localdesk::ui::SettingsPage::unattEnabledChanged, &tray,
        [&tray](bool on) { tray.set_unattended_badge(on); });
    // 同名覆盖策略变更 → FileService 热生效（Doc11 §4.2）
    QObject::connect(
        win.settingsPage(),
        &sc::localdesk::ui::SettingsPage::overwritePolicyChanged, &win,
        [files](const QString& policy) {
            files->set_overwrite_policy(policy.toStdString());
        });
    // 可执行后缀拦截开关变更 → FileService 热生效（Doc19 §5）
    QObject::connect(
        win.settingsPage(), &sc::localdesk::ui::SettingsPage::blockExecutableChanged,
        &win, [files](bool on) { files->set_block_executable(on); });
    // 托盘三键接线（Doc02 §5.4）：显示主窗 / 停止服务 toggle / 退出程序
    // 显示主窗必须先清 minimized 位再 show：show() 对最小化窗口不还原
    //（经典 Qt 缺陷），保留 maximized/fullscreen 其余状态位
    QObject::connect(
        &tray, &sc::localdesk::platform::TrayController::showMainRequested, &tray,
        [&win] {
            if ((win.windowState() & Qt::WindowMinimized) != 0) {
                win.setWindowState(win.windowState() & ~Qt::WindowMinimized);
            }
            win.show();
            win.raise();
            win.activateWindow();
        });
    bool service_stopped = false;
    QObject::connect(
        &tray, &sc::localdesk::platform::TrayController::stopServiceRequested, &tray,
        [&] {
            if (!service_stopped) {
                sessions->close_session(
                    sc::localdesk::protocol::CloseReason::Normal);  // Idle 直返
                transport->close();
                discovery.stop();
                service_stopped = true;
                tray.set_service_stopped(true);
                SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Warn, "tray",
                         "服务已停止（监听+心跳）");
            }
            else if (transport->start_server(
                         static_cast<uint16_t>(cfg.ws_port))) {
                service_stopped = false;
                if (cfg.multicast_enabled) {
                    (void)discovery.start();  // 恢复心跳（停止时一并关停）
                }
                tray.set_service_stopped(false);
                SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Info, "tray",
                         "服务已恢复");
            }
            else {
                SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Error, "tray",
                         "服务恢复失败（端口被占用？）");
            }
        });
    QObject::connect(&tray, &sc::localdesk::platform::TrayController::quitRequested,
                     &tray, [] { QApplication::quit(); });
    // 无人值守接入气泡（Doc16 §2.5 全程审计可见；审计 Warn 由服务层落盘）
    bus->subscribe<sc::localdesk::Evt_UnattendedLogin>(
        [&tray](const sc::localdesk::Evt_UnattendedLogin& e) {
            QMetaObject::invokeMethod(
                &tray,
                [&tray, e] {
                    tray.notify(QCoreApplication::translate("WidgetsMain", "无人值守接入"),
                                QCoreApplication::translate("WidgetsMain", "【%1】已通过密码接入")
                                    .arg(QString::fromStdString(e.device_alias)));
                },
                Qt::QueuedConnection);
        });
    {
        auto current_peer = std::make_shared<QString>();
        auto wm_timer = new QTimer(&tray);
        wm_timer->setInterval(60 * 1000);
        QObject::connect(wm_timer, &QTimer::timeout,
                         [&stream, current_peer] {
                             if (current_peer->isEmpty()) {
                                 return;
                             }
                             const QImage wm = sc::localdesk::platform::
                                 render_session_watermark(*current_peer);
                             if (!wm.isNull()) {
                                 auto buf = std::make_shared<std::vector<uint8_t>>(
                                     wm.bits(), wm.bits()
                                                    + static_cast<size_t>(
                                                        wm.sizeInBytes()));
                                 stream->set_watermark(std::move(buf), wm.width(),
                                                       wm.height());
                             }
                         });
        QObject::connect(
            &tray, &sc::localdesk::platform::TrayController::disconnectRequested,
            [&sessions, &logger, &tray] {
                using sc::localdesk::foundation::LogLevel;
                SCLD_LOG(logger, LogLevel::Warn, "tray", "托盘一键断开所有远程会话");
                sessions->close_session(sc::localdesk::protocol::CloseReason::Normal);
                tray.notify(QCoreApplication::translate("WidgetsMain", "远程协助"),
                            QCoreApplication::translate("WidgetsMain", "已断开所有远程会话"));
            });

        // 键鼠冻结（Doc19 §2.1）：托盘勾选 ↔ platform 低级钩子；30 分钟
        // 上限 + 会话断开自动解除 + 快捷键自解回执（逃生通道，同 QML 版）
        auto* freeze_cap = new QTimer(&tray);
        freeze_cap->setSingleShot(true);
        freeze_cap->setInterval(30 * 60 * 1000);
        const auto unfreeze_and_sync = [&](const char* why) {
            using sc::localdesk::foundation::LogLevel;
            (void)sc::localdesk::platform::set_input_frozen(false);
            tray.set_input_frozen_state(false);
            freeze_cap->stop();
            SCLD_LOG(logger, LogLevel::Warn, "tray", why);
        };
        QObject::connect(freeze_cap, &QTimer::timeout, &tray, [&] {
            if (sc::localdesk::platform::is_input_frozen()) {
                unfreeze_and_sync("键鼠冻结达 30 分钟上限，已自动解除");
            }
        });
        sc::localdesk::platform::set_freeze_changed_callback([&](bool frozen) {
            if (!frozen) {
                unfreeze_and_sync("键鼠冻结已通过快捷键 Ctrl+Alt+Shift+F12 解除");
            }
        });
        QObject::connect(
            &tray, &sc::localdesk::platform::TrayController::freezeInputRequested,
            &tray, [&](bool on) {
                using sc::localdesk::foundation::LogLevel;
                if (sc::localdesk::platform::set_input_frozen(on)) {
                    tray.set_input_frozen_state(on);
                    if (on) {
                        freeze_cap->start();
                        SCLD_LOG(logger, LogLevel::Warn, "tray",
                                 "已冻结本机键鼠输入（画面继续；"
                                 "Ctrl+Alt+Shift+F12 或托盘取消勾选解除）");
                    }
                    else {
                        freeze_cap->stop();
                        SCLD_LOG(logger, LogLevel::Info, "tray", "已解除键鼠冻结");
                    }
                }
                else {
                    tray.set_input_frozen_state(false);
                    SCLD_LOG(logger, LogLevel::Warn, "tray",
                             "键鼠冻结设置失败（输入钩子注册未生效）");
                }
            });
        // 会话结束自动解除冻结（冻结是会话级状态）
        bus->subscribe<Evt_SessionClosed>(
            [&tray, &logger, &freeze_cap](const Evt_SessionClosed&) {
                using sc::localdesk::foundation::LogLevel;
                QMetaObject::invokeMethod(
                    &tray,
                    [&] {
                        if (sc::localdesk::platform::is_input_frozen()) {
                            (void)sc::localdesk::platform::set_input_frozen(false);
                            tray.set_input_frozen_state(false);
                            freeze_cap->stop();
                            SCLD_LOG(logger, LogLevel::Info, "tray",
                                     "会话已断开，键鼠冻结自动解除");
                        }
                    },
                    Qt::QueuedConnection);
            });
        bus->subscribe<Evt_SessionStart>(
            [&tray, &stream, wm_timer, current_peer](const Evt_SessionStart& e) {
                QMetaObject::invokeMethod(
                    &tray,
                    [&tray, &stream, wm_timer, current_peer, e] {
                        *current_peer = QString::fromStdString(e.device_alias);
                        tray.set_session_active(true, *current_peer);
                        const QImage wm = sc::localdesk::platform::
                            render_session_watermark(*current_peer);
                        if (!wm.isNull()) {
                            // 深拷贝自持缓冲（QImage 析构后混合线程仍引用）
                            auto buf = std::make_shared<std::vector<uint8_t>>(
                                wm.bits(),
                                wm.bits() + static_cast<size_t>(wm.sizeInBytes()));
                            stream->set_watermark(std::move(buf), wm.width(),
                                                  wm.height());
                        }
                        wm_timer->start();
                    },
                    Qt::QueuedConnection);
            });
        bus->subscribe<Evt_SessionClosed>(
            [&tray, &stream, wm_timer, current_peer](const Evt_SessionClosed&) {
                QMetaObject::invokeMethod(
                    &tray,
                    [&tray, &stream, wm_timer, current_peer] {
                        current_peer->clear();
                        wm_timer->stop();
                        tray.set_session_active(false, {});
                        stream->set_watermark(nullptr, 0, 0);
                    },
                    Qt::QueuedConnection);
            });
    }

    // 设备页接真数据：本机卡真值 + 1s 快照对账（增量刷新，Doc18 §3.4）
    if (auto* dev_page = win.devicePage()) {
        dev_page->bind_services(aliases.get(), &trust_store);
        dev_page->set_self(QString::fromStdString(cfg.alias),
                           QString::fromStdString(id_service.self_code()));
        // 手动添加设备入口（Doc19 §6.3）：页面收集输入 → 桥校验/持久化/注入
        dev_page->set_manual_add_handler(
            [&clip_bridge](const QString& alias, const QString& ip, uint16_t port) {
                return clip_bridge.addManualPeer(alias, ip, static_cast<int>(port));
            });
        auto* tick = new QTimer(&win);
        QObject::connect(tick, &QTimer::timeout, dev_page,
                         &sc::localdesk::ui::DeviceListPage::apply_snapshot);
        tick->start(1000);
        dev_page->apply_snapshot();
    }

    // 控制端解码管线（Doc18 §4.2）：常驻启动（无帧零开销），帧达即渲染
    sc::localdesk::platform::VideoPipeline video(bus, logger, &app);
    video.start();
    if (auto* rv = win.remoteViewPage()) {
        QObject::connect(&video,
                         &sc::localdesk::platform::VideoPipeline::frameReady,
                         rv, &sc::localdesk::ui::RemoteViewPage::on_frame);
        // 占位帧（Doc19 §4.2）：采集失败灰底提示（queued 跨线程）
        QObject::connect(&video,
                         &sc::localdesk::platform::VideoPipeline::placeholderReady,
                         rv, &sc::localdesk::ui::RemoteViewPage::on_placeholder);
        rv->set_session(sessions.get());  // 键鼠透传出口（Doc18 §4.4）
        rv->bind_config(&ini, &cfg);  // 剪贴板开关 + 缩放模式（Doc19 §5 P2/§4.4）
        // 会话关闭复位：清帧回空态、隐藏工具条（无会话不可点断开）
        bus->subscribe<Evt_SessionClosed>([rv](const Evt_SessionClosed&) {
            QMetaObject::invokeMethod(rv, &sc::localdesk::ui::RemoteViewPage::on_session_closed,
                                      Qt::QueuedConnection);
        });
        // 会话建立：角色/对端快照 + 工具条恢复（无帧会话断开可用，实战踩坑）
        bus->subscribe<Evt_SessionStart>([rv](const Evt_SessionStart& e) {
            QMetaObject::invokeMethod(
                rv,
                [rv, alias = QString::fromStdString(e.device_alias), ro = e.read_only] {
                    rv->on_session_started(alias);
                    rv->on_read_only(ro);  // 只读徽标（P1 控制端知情）
                },
                Qt::QueuedConnection);
        });
    }

    // 文件传输接线（Doc18 §5）：Evt_File* → 行卡 + 发送入口 + 接收确认
    if (auto* fp = win.fileTransferPage()) {
        QObject::connect(fp, &sc::localdesk::ui::FileTransferPage::filesPicked, fp,
                         [files, fp, &logger](const QStringList& paths) {
                             for (const QString& p : paths) {
                                 if (!files->send_file(p.toStdString())) {
                                     SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Warn, "file",
                                              "send_file 失败 " + p.toStdString());
                                 }
                             }
                         });
        // 排队中条目取消（Doc19 §5 P2）：排队态出队即清，传输中走既有 abort 路径
        QObject::connect(fp, &sc::localdesk::ui::FileTransferPage::cancelRequested, fp,
                         [files](const QString& fid) {
                             files->cancel(fid.toStdString());
                         });
        bus->subscribe<Evt_FileProgress>([fp](const Evt_FileProgress& e) {
            QMetaObject::invokeMethod(fp, [fp, e] {
                fp->on_file_progress(QString::fromStdString(e.file_id),
                                     QString::fromStdString(e.name),
                                     static_cast<qint64>(e.transferred),
                                     static_cast<qint64>(e.total),
                                     e.dir == FileDir::Recv ? 1 : 0);
            }, Qt::QueuedConnection);
        });
        bus->subscribe<Evt_FileDone>([fp](const Evt_FileDone& e) {
            QMetaObject::invokeMethod(fp, [fp, e] {
                fp->on_file_done(QString::fromStdString(e.file_id),
                                 QString::fromStdString(e.name),
                                 e.dir == FileDir::Recv ? 1 : 0);
            }, Qt::QueuedConnection);
        });
        bus->subscribe<Evt_FileFailed>([fp](const Evt_FileFailed& e) {
            QMetaObject::invokeMethod(fp, [fp, e] {
                // 可执行拦截（Doc19 §5）：独立失败态文案「已拦截可执行文件」
                if (e.reason == FileFailReason::Blocked) {
                    fp->on_file_blocked(QString::fromStdString(e.file_id),
                                        QString::fromStdString(e.name),
                                        e.dir == FileDir::Recv ? 1 : 0);
                    return;
                }
                fp->on_file_failed(QString::fromStdString(e.file_id),
                                   QString::fromStdString(e.name),
                                   e.dir == FileDir::Recv ? 1 : 0);
            }, Qt::QueuedConnection);
        });
        // 出站排队登记（Doc19 §5 P2）：行卡显示「排队中」
        bus->subscribe<Evt_FileQueued>([fp](const Evt_FileQueued& e) {
            QMetaObject::invokeMethod(fp, [fp, e] {
                fp->on_file_queued(QString::fromStdString(e.file_id),
                                   QString::fromStdString(e.name),
                                   static_cast<qint64>(e.size));
            }, Qt::QueuedConnection);
        });
        // 接收前置确认（Doc11 §4.3）：QMessageBox 问询（玻璃化随 P4 专项）；
        // SCLD_SMOKE_FILE=1 冒烟钩子自动同意（E2E 回环收发）
        const bool smoke_file = qEnvironmentVariable("SCLD_SMOKE_FILE") == "1";
        bus->subscribe<Evt_FileMetaReceived>([&win, files, &logger,
                                              smoke_file](const Evt_FileMetaReceived& e) {
            QMetaObject::invokeMethod(
                &win,
                [&win, files, &logger, smoke_file, e] {
                    if (smoke_file) {
                        (void)files->accept_pending(e.file_id);
                        SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Info, "smoke",
                                 "auto accept file_id=" + e.file_id);
                        return;
                    }
                    const QString alias = QString::fromStdString(e.device_alias);
                    const QString name = QString::fromStdString(e.name);
                    // parent 挂主窗（门面修复点）：原 nullptr 使模态框
                    // 不以主窗为父，层叠时可能落到主窗后面
                    if (GlassDialog::question(
                            &win, QCoreApplication::translate("WidgetsMain", "文件接收请求"),
                            QCoreApplication::translate("WidgetsMain", "%1 向本机发送文件：\n%2（%3 字节）\n是否接收？")
                                .arg(alias.isEmpty() ? QCoreApplication::translate("WidgetsMain", "对方") : alias, name)
                                .arg(e.size))) {
                        (void)files->accept_pending(e.file_id);
                        SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Info, "file",
                                 "接收确认 file_id=" + e.file_id);
                    } else {
                        files->reject_pending(e.file_id);
                        SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Info, "file",
                                 "接收拒绝 file_id=" + e.file_id);
                    }
                },
                Qt::QueuedConnection);
        });
        // 同名冲突三选项（Doc19 §5）：目标已存在时弹 覆盖/重命名/跳过 +
        // 「记住本次选择」（会话级记忆，断开自动失效，不落盘 config）
        bus->subscribe<Evt_FileConflict>([&win, files](const Evt_FileConflict& e) {
            QMetaObject::invokeMethod(
                &win,
                [&win, files, e] {
                    const QString alias = QString::fromStdString(e.device_alias);
                    const QString name = QString::fromStdString(e.name);
                    QMessageBox box(&win);
                    box.setWindowTitle(QCoreApplication::translate("WidgetsMain", "同名文件冲突"));
                    box.setIcon(QMessageBox::Question);
                    box.setText(QCoreApplication::translate("WidgetsMain", "%1 发送的文件已存在：\n%2（%3 字节）")
                                    .arg(alias.isEmpty() ? QCoreApplication::translate("WidgetsMain", "对方") : alias,
                                         name)
                                    .arg(e.size));
                    box.setCheckBox(new QCheckBox(QCoreApplication::translate("WidgetsMain", "记住本次选择（本次会话有效）"),
                                                  &box));
                    QPushButton* over =
                        box.addButton(QCoreApplication::translate("WidgetsMain", "覆盖"), QMessageBox::AcceptRole);
                    box.addButton(QCoreApplication::translate("WidgetsMain", "重命名保存"), QMessageBox::YesRole);
                    QPushButton* skip =
                        box.addButton(QCoreApplication::translate("WidgetsMain", "跳过"), QMessageBox::RejectRole);
                    box.setDefaultButton(skip);
                    (void)box.exec();
                    QString policy;
                    if (box.clickedButton() == over) {
                        policy = QStringLiteral("overwrite");
                    } else if (box.clickedButton() == skip) {
                        policy = QStringLiteral("skip");
                    } else {
                        policy = QStringLiteral("rename");
                    }
                    const bool remember = box.checkBox() != nullptr && box.checkBox()->isChecked();
                    (void)files->resolve_conflict(e.file_id, policy.toStdString(), remember);
                },
                Qt::QueuedConnection);
        });
    }

    // 冒烟钩子（Doc18 §5 E2E）：SCLD_SMOKE_FILE=1 时 Running 后 3s 自动生成
    // 随机文件发送（大小 SCLD_SMOKE_FILE_MB，默认 8MB；接收端 confirm 钩子自动同意）
    if (qEnvironmentVariable("SCLD_SMOKE_FILE") == "1") {
        bus->subscribe<Evt_SessionStart>([files, &logger](const Evt_SessionStart&) {
            QTimer::singleShot(3000, [files, &logger] {
                const QString path =
                    QCoreApplication::applicationDirPath() + "/smoke_file.bin";
                QFile f(path);
                if (f.open(QIODevice::WriteOnly)) {
                    qint64 mb =
                        qEnvironmentVariable("SCLD_SMOKE_FILE_MB").toLongLong();
                    if (mb <= 0) {
                        mb = 8;
                    }
                    const qint64 kSize = mb * 1024 * 1024;
                    QByteArray blk(1024 * 1024, 0);
                    for (int i = 0; i < blk.size(); ++i) {
                        blk[i] =
                            static_cast<char>(QRandomGenerator::global()->generate());
                    }
                    for (qint64 off = 0; off < kSize; off += blk.size()) {
                        f.write(blk.constData(),
                                static_cast<qint64>(
                                    qMin<qint64>(blk.size(), kSize - off)));
                    }
                    f.close();
                    SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Info,
                             "smoke",
                             "smoke file gen " + path.toStdString() + " size="
                                 + std::to_string(f.size()));
                } else {
                    SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Warn,
                             "smoke",
                             "smoke file gen open 失败 " + path.toStdString()
                                 + " err=" + f.errorString().toStdString());
                }
                if (files->send_file(path.toStdString())) {
                    SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Info, "smoke",
                             "smoke file send begin " + path.toStdString());
                } else {
                    SCLD_LOG(logger, sc::localdesk::foundation::LogLevel::Error,
                             "smoke", "smoke send_file 失败");
                }
            });
        });
    }

    // 剪贴板监视/配置读写桥已在装配期建立（clip_bridge，活到 exec 退出）
    // 单实例唤起：二次启动把首实例主窗带到前台
    guard.set_raise_callback([&win] {
        win.showNormal();
        win.raise();
        win.activateWindow();
    });

    // TODO(V1.0): 复用 main.cpp 的会话/文件/推流服务全量接线（演示期仅发现闭环）
    return app.exec();
}

    #endif
#endif
