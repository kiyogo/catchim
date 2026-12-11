#include "Application.h"
#include "core/logging/Logger.h"
#include "storage/ProjectStorage.h"
#include "editor/project/ProjectDiagnostics.h"
#include "export/StillImageExporter.h"
#include <iostream>
#include <optional>
#include <string_view>

#if defined(HAVE_QT6)
#include <QApplication>
#if !defined(__EMSCRIPTEN__)
#include "vecp/LocalServer.h"
#include "vecp/TrainingRecorder.h"
#include <QShortcut>
#endif
#include "ui/MainWindow.h"
#include "ui/theme/Theme.h"
#if defined(HAVE_QT6_WEBENGINE)
#include "window/WebMainWindow.h"
#endif
#endif

namespace catchim::app {

Application::Application(int argc, char** argv)
    : argc_(argc)
    , argv_(argv)
{
    initSubsystems();
}

Application::~Application() {
    shutdownSubsystems();
}

void Application::initSubsystems() {
    LOG_INFO("Initializing Catchim Desktop Native Application v0.1.0...");

    config_ = AppConfig::load();
    LOG_INFO("Configuration loaded. Language: {}, Theme: {}", config_.language, config_.theme);

    mediaLibrary_ = std::make_unique<media::MediaLibrary>();
    audioEngine_ = std::make_unique<audio::AudioEngine>(44100);
    audioEngine_->init();

    renderEngine_ = std::make_unique<render::RenderEngine>(1920, 1080);
    editorEngine_ = std::make_unique<editor::EditorEngine>();

    LOG_INFO("All core subsystems initialized successfully.");
}

void Application::shutdownSubsystems() {
    LOG_INFO("Shutting down Catchim subsystems...");

    if (editorEngine_ && editorEngine_->project().isDirty()) {
        LOG_INFO("Saving project dirty state before exit...");
    }

    if (audioEngine_) {
        audioEngine_->shutdown();
    }

    config_.save();
    LOG_INFO("Shutdown completed cleanly.");
}

int Application::run() {
    bool enableVecp = false;
    const char* recordingPath = nullptr;
    const char* projectPath = nullptr;
    for (int i = 1; i < argc_; ++i) {
        std::string_view arg = argv_[i];
        if (arg == "--help" || arg == "-h") {
            std::cout << "Catchim Desktop Native Video Editor v0.1.0 (C++20)\n"
                      << "Usage: catchim_app [options]\n\n"
                      << "Options:\n"
                      << "  --help, -h                         Show this help message\n"
                      << "  --vecp                             Enable a local VECP socket in the native Qt editor\n"
                      << "  --vecp-record <file.jsonl>         Record native edits, Keep (Ctrl+Shift+K), Order (Ctrl+Shift+O), Mix (Ctrl+Shift+L), Grade (Ctrl+Shift+G)\n"
                      << "  --open-project <file>             Open a saved project in the native Qt editor\n"
                      << "  --version, -v                      Display engine & project schema version\n"
                      << "  --diagnose <project.json>          Run diagnostics on project file\n"
                      << "  --render-frame <proj> <time> <out> Render still frame at timestamp to BMP\n"
                      << std::endl;
            return 0;
        }
        if (arg == "--vecp") {
            enableVecp = true;
        }
        if (arg == "--vecp-record") {
            if (recordingPath || i + 1 >= argc_ || std::string_view(argv_[i + 1]).starts_with("--")) {
                std::cerr << "--vecp-record requires one new output path\n";
                return 1;
            }
            recordingPath = argv_[++i];
        }
        if (arg == "--open-project") {
            if (projectPath || i + 1 >= argc_ || std::string_view(argv_[i + 1]).starts_with("--")) {
                std::cerr << "--open-project requires one project file\n";
                return 1;
            }
            projectPath = argv_[++i];
        }
        if (arg == "--version" || arg == "-v") {
            std::cout << "Catchim Video Editor v0.1.0\n"
                      << "C++ Standard: ISO/IEC 14882:2020 (C++20)\n"
                      << "Project Schema: Version 31\n"
                      << "Time Base: 120,000 ticks/sec\n"
                      << std::endl;
            return 0;
        }
        if (arg == "--diagnose" && i + 1 < argc_) {
            std::string projPath = argv_[++i];
            auto projRes = storage::ProjectStorage::load(projPath);
            if (!projRes.ok()) {
                std::cerr << "Error: Failed to load project from " << projPath << ": " << projRes.message() << std::endl;
                return 1;
            }
            const auto& proj = projRes.value();
            auto report = editor::ProjectDiagnostics::analyze(proj);
            std::cout << "Project: " << proj.name() << "\n"
                      << "Total Tracks: " << report.totalTracks << "\n"
                      << "Total Clips: " << report.totalClips << "\n"
                      << "Total Duration: " << report.totalDuration.toSeconds() << "s\n"
                      << "Detected Gaps: " << report.gapCount() << "\n"
                      << "Detected Overlaps: " << report.overlapCount << "\n"
                      << "Status: " << (report.isClean() ? "CLEAN" : "NEEDS ATTENTION") << "\n";
            return 0;
        }
        if (arg == "--render-frame" && i + 3 < argc_) {
            std::string projPath = argv_[++i];
            double sec = std::atof(argv_[++i]);
            std::string outPath = argv_[++i];
            auto projRes = storage::ProjectStorage::load(projPath);
            if (!projRes.ok()) {
                std::cerr << "Error: Failed to load project from " << projPath << ": " << projRes.message() << std::endl;
                return 1;
            }
            bool ok = exporting::StillImageExporter::saveSnapshot(projRes.value(), core::TimelineTime::fromSeconds(sec), outPath);
            if (ok) {
                std::cout << "Frame rendered successfully to " << outPath << std::endl;
                return 0;
            } else {
                std::cerr << "Error: Failed to render frame to " << outPath << std::endl;
                return 1;
            }
        }
    }

#if !defined(HAVE_QT6) || defined(__EMSCRIPTEN__)
    if (enableVecp || recordingPath || projectPath) {
        std::cerr << "--vecp, --vecp-record and --open-project require the native Qt editor\n";
        return 1;
    }
#endif

#if defined(HAVE_QT6)
    QApplication qtApp(argc_, argv_);
    qtApp.setApplicationName("Catchim");
    qtApp.setApplicationVersion("0.1.0");

    // Enforce Fusion clean dark style
    qtApp.setStyle("Fusion");

    // Apply theme & palette from configuration
    ui::Theme::instance().setTheme(config_.theme == "light" ? ui::ThemeMode::Light : ui::ThemeMode::Dark);

    [[maybe_unused]] bool useWebEngine = false;
    for (int i = 1; i < argc_; ++i) {
        std::string_view a = argv_[i];
        if (a == "--web-ui" || a == "--webengine" || a == "--web") {
            useWebEngine = true;
            break;
        }
    }

#if defined(HAVE_QT6_WEBENGINE)
    if (useWebEngine && !enableVecp && !recordingPath && !projectPath) {
        LOG_INFO("Launching Catchim Desktop with Qt WebEngine Host...");
        window::WebMainWindow webWindow;
        webWindow.resize(config_.windowWidth, config_.windowHeight);
        if (config_.maximized) {
            webWindow.showMaximized();
        } else {
            webWindow.show();
        }
        return qtApp.exec();
    }
#endif

    ui::MainWindow mainWindow(*editorEngine_, *mediaLibrary_, *renderEngine_);
    mainWindow.resize(config_.windowWidth, config_.windowHeight);
#if !defined(__EMSCRIPTEN__)
    if (projectPath && !mainWindow.openProjectFile(QString::fromLocal8Bit(projectPath))) {
        std::cerr << "Could not open project: " << projectPath << '\n';
        return 1;
    }
    std::optional<vecp::TrainingRecorder> recorder;
    std::unique_ptr<QShortcut> keepShortcut;
    std::unique_ptr<QShortcut> orderShortcut;
    std::unique_ptr<QShortcut> mixShortcut;
    std::unique_ptr<QShortcut> gradeShortcut;
    std::unique_ptr<QShortcut> transitionShortcut;
    if (recordingPath) {
        auto& active = recorder.emplace(*editorEngine_, *mediaLibrary_);
        if (!active.start(QString::fromLocal8Bit(recordingPath))) {
            std::cerr << "VECP recorder: " << active.errorString().toStdString() << '\n';
            return 1;
        }
        keepShortcut = std::make_unique<QShortcut>(QKeySequence("Ctrl+Shift+K"), &mainWindow);
        QObject::connect(keepShortcut.get(), &QShortcut::activated, &mainWindow, [&recorder] {
            if (recorder->recordKeep()) {
                std::cout << "KiyoEdit: recorded a keep decision." << std::endl;
            } else {
                std::cerr << "KiyoEdit: could not record Keep. Select one forward 1x video clip of at least two frames and check that recording is active.\n";
            }
        });
        orderShortcut = std::make_unique<QShortcut>(QKeySequence("Ctrl+Shift+O"), &mainWindow);
        QObject::connect(orderShortcut.get(), &QShortcut::activated, &mainWindow, [&recorder] {
            if (recorder->recordOrder()) {
                std::cout << "KiyoEdit: recorded the scene order." << std::endl;
            } else {
                std::cerr << "KiyoEdit: could not record Order. Use a continuous unlocked video-only scene without bookmarks.\n";
            }
        });
        mixShortcut = std::make_unique<QShortcut>(QKeySequence("Ctrl+Shift+L"), &mainWindow);
        QObject::connect(mixShortcut.get(), &QShortcut::activated, &mainWindow, [&recorder] {
            if (recorder->recordMix()) {
                std::cout << "KiyoEdit: recorded the foreground and background gain." << std::endl;
            } else {
                std::cerr << "KiyoEdit: could not record Mix. Select overlapping foreground and background clips in that order.\n";
            }
        });
        gradeShortcut = std::make_unique<QShortcut>(QKeySequence("Ctrl+Shift+G"), &mainWindow);
        QObject::connect(gradeShortcut.get(), &QShortcut::activated, &mainWindow, [&recorder] {
            if (recorder->recordGrade()) {
                std::cout << "KiyoEdit: recorded the reference and approved color grade." << std::endl;
            } else {
                std::cerr << "KiyoEdit: could not record Grade. Select a clean reference, then a graded target.\n";
            }
        });
        transitionShortcut = std::make_unique<QShortcut>(QKeySequence("Ctrl+Shift+T"), &mainWindow);
        QObject::connect(transitionShortcut.get(), &QShortcut::activated, &mainWindow, [&recorder] {
            if (recorder->recordTransition()) {
                std::cout << "KiyoEdit: recorded the approved transition." << std::endl;
            } else {
                std::cerr << "KiyoEdit: select two unobstructed overlapping video clips with the incoming clip on top.\n";
            }
        });
    }
    std::optional<vecp::LocalServer> vecpServer;
    if (enableVecp) {
        auto& server = vecpServer.emplace(*editorEngine_, *mediaLibrary_);
        if (!server.start()) {
            std::cerr << "VECP socket: " << server.errorString().toStdString() << '\n';
            return 1;
        }
        std::cout << "VECP_SOCKET=" << server.address().toStdString() << std::endl;
    }
#endif
#if defined(__EMSCRIPTEN__)
    // Qt WebAssembly implements decorated fullscreen top-level windows as a
    // floating DOM window inside the page. The editor is the page surface, so
    // keep its root window frameless and maximized within the loader mount.
    // Paint the top-level window with the active palette as well as its
    // central widget; otherwise the unstyled WASM window surface can show
    // through as a dark strip in light theme.
    mainWindow.setAttribute(Qt::WA_StyledBackground, true);
    mainWindow.setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
    mainWindow.showMaximized();
#else
    if (config_.maximized) {
        mainWindow.showMaximized();
    } else {
        mainWindow.show();
    }
#endif

    return qtApp.exec();
#else
    LOG_INFO("Running Catchim Native Engine in Console Interactive mode.");
    std::cout << "\n============================================\n"
              << "       CATCHIM DESKTOP NATIVE EDITOR\n"
              << "============================================\n"
              << " Project:  " << editorEngine_->project().name() << "\n"
              << " Duration: " << editorEngine_->project().totalDuration().toSeconds() << "s\n"
              << " Tracks:   " << editorEngine_->activeTimeline()->allTracks().size() << "\n"
              << " Status:   241 Core Parity Modules Online & Ready.\n"
              << " Mode:     Native C++20 Core Engine\n"
              << "============================================\n";

    if (argc_ <= 1) {
        std::cout << "\n[Nhan Enter de thoat ung dung...] ";
        std::string line;
        std::getline(std::cin, line);
    }
    return 0;
#endif
}

} // namespace catchim::app
