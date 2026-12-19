#include "plasma/config_store.hpp"
#include "plasma/daemon.hpp"
#include "plasma/ipc.hpp"

#include <nlohmann/json.hpp>

#include <QGuiApplication>
#include <QSocketNotifier>

#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

#include <QByteArray>

namespace {

int g_sigPipe[2] = {-1, -1};

void handleSignal(int) {
    char b = 1;
    if (g_sigPipe[1] >= 0)
        (void)write(g_sigPipe[1], &b, 1);
}

void printUsage() {
    std::printf(
        "PlasmaCapture — KDE Plasma 6 screenshot, OCR & screen-recording suite (ported from HyprCapture)\n\n"
        "Usage:\n"
        "  plasmacapture open [region|fullscreen|window]        Select target and capture\n"
        "  plasmacapture open-editor [region|fullscreen|window] Select target and open annotation editor\n"
        "  plasmacapture ocr [region|window|fullscreen] [--copy]\n"
        "                                                       Select target and read/select text right on the image (--copy to copy all immediately)\n"
        "  plasmacapture translate [region|window|fullscreen]   Select target and translate text directly on the image (offline)\n"
        "  plasmacapture pin <image>                            Pin an image as a floating desktop overlay\n"
        "  plasmacapture quick [region|fullscreen|window]       Capture immediately without overlay\n"
        "  plasmacapture record [region|fullscreen|window]      Open overlay in recording mode\n"
        "  plasmacapture record-toggle [region|fullscreen|window] Start recording or stop active recording\n"
        "  plasmacapture record-stop                            Stop active recording\n"
        "  plasmacapture clipboard-get [--type MIME]            Print current clipboard payload from daemon\n"
        "  plasmacapture clipboard-clear                        Clear current clipboard via daemon\n"
        "  plasmacapture status                                 Print daemon & recording JSON status\n"
        "  plasmacapture config-path                            Print configuration file path\n"
        "  plasmacapture daemon                                 Run background PlasmaCapture daemon\n");
}

int runDaemon(int argc, char** argv) {
    QGuiApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("plasmacapture"));
    app.setDesktopFileName(QStringLiteral("org.plasmacapture.PlasmaCapture"));
    app.setQuitOnLastWindowClosed(false);

    if (pipe(g_sigPipe) == 0) {
        auto* sn = new QSocketNotifier(g_sigPipe[0], QSocketNotifier::Read, &app);
        QObject::connect(sn, &QSocketNotifier::activated, &app, [&] {
            char b = 0;
            (void)read(g_sigPipe[0], &b, 1);
            app.quit();
        });
        std::signal(SIGINT, handleSignal);
        std::signal(SIGTERM, handleSignal);
    }
    std::signal(SIGPIPE, SIG_IGN);

    hyprcapture::plasma::PlasmaDaemon daemon;
    std::string err;
    if (!daemon.start(&err)) {
        std::fprintf(stderr, "plasmacapture daemon: %s\n", err.c_str());
        return 1;
    }

    const int rc = app.exec();
    daemon.stop();
    return rc;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        printUsage();
        return 0;
    }

    const std::string cmd = argv[1];
    if (cmd == "-h" || cmd == "--help" || cmd == "help") {
        printUsage();
        return 0;
    }
    if (cmd == "config-path") {
        hyprcapture::plasma::ensureDefaultConfigFile();
        std::printf("%s\n", hyprcapture::plasma::configFilePath().c_str());
        return 0;
    }
    if (cmd == "daemon") {
        return runDaemon(argc, argv);
    }

    std::string mode;
    if (argc >= 3)
        mode = argv[2];

    nlohmann::json req;
    bool autoStart = true;
    if (cmd == "open") {
        req = {{"command", "open"}, {"mode", mode}};
    } else if (cmd == "open-editor" || cmd == "open_editor" || cmd == "editor") {
        req = {{"command", "open_editor"}, {"mode", mode}};
    } else if (cmd == "ocr") {
        std::string ocrMode;
        bool directCopy = false;
        for (int i = 2; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--copy" || arg == "--direct" || arg == "-c") {
                directCopy = true;
            } else if (arg == "--editor" || arg == "-e" || arg == "--interactive") {
                directCopy = false;
            } else if (ocrMode.empty()) {
                ocrMode = arg;
            } else {
                std::fprintf(stderr, "plasmacapture ocr: unexpected argument '%s'\n", arg.c_str());
                return 64;
            }
        }
        req = {{"command", "ocr"}, {"mode", ocrMode}, {"copy", directCopy}, {"editor", !directCopy}};
    } else if (cmd == "translate") {
        req = {{"command", "translate"}, {"mode", mode}};
    } else if (cmd == "pin") {
        if (argc < 3 || std::string(argv[2]).empty()) {
            std::fprintf(stderr, "plasmacapture pin: image path is required\n");
            return 64;
        }
        std::error_code ec;
        const auto absPath = std::filesystem::absolute(argv[2], ec);
        req = {{"command", "pin"}, {"path", ec ? std::string(argv[2]) : absPath.string()}};
    } else if (cmd == "quick") {
        req = {{"command", "quick"}, {"mode", mode}};
    } else if (cmd == "record") {
        req = {{"command", "record"}, {"mode", mode}};
    } else if (cmd == "record-toggle" || cmd == "record_toggle") {
        req = {{"command", "record_toggle"}, {"mode", mode}};
    } else if (cmd == "record-stop" || cmd == "record_stop") {
        req = {{"command", "record_stop"}};
        autoStart = false;
    } else if (cmd == "clipboard-clear" || cmd == "clipboard_clear") {
        req = {{"command", "clipboard_clear"}};
        autoStart = false;
    } else if (cmd == "clipboard-get" || cmd == "clipboard_get") {
        std::string mime = "text/plain;charset=utf-8";
        for (int i = 2; i < argc; ++i) {
            const std::string arg = argv[i];
            if ((arg == "--type" || arg == "-t") && i + 1 < argc) {
                mime = argv[++i];
            } else if (arg == "--list-types" || arg == "-l") {
                mime.clear();
            } else {
                mime = arg;
            }
        }
        req = {{"command", "clipboard_get"}, {"mime", mime}, {"snapshot", mime.empty()}};
        autoStart = false;
    } else if (cmd == "status") {
        req = {{"command", "status"}};
    } else {
        std::fprintf(stderr, "plasmacapture: unknown command '%s'\n", cmd.c_str());
        printUsage();
        return 64;
    }

    const auto reply = hyprcapture::plasma::sendDaemonRequest(req.dump(), 15000, autoStart);
    if (!reply.ok) {
        std::fprintf(stderr, "plasmacapture: %s\n", reply.error.empty() ? "request failed" : reply.error.c_str());
        return 1;
    }
    if (cmd == "status") {
        std::printf("%s\n", reply.payload.c_str());
    } else if (cmd == "clipboard-get" || cmd == "clipboard_get") {
        const auto parsed = nlohmann::json::parse(reply.payload, nullptr, false);
        if (!parsed.is_object())
            return 1;
        if (req.value("snapshot", false)) {
            if (parsed.contains("formats") && parsed["formats"].is_array()) {
                for (const auto& f : parsed["formats"]) {
                    if (f.is_string())
                        std::printf("%s\n", f.get<std::string>().c_str());
                }
            }
            if (parsed.contains("image_path") && parsed["image_path"].is_string())
                unlink(parsed["image_path"].get<std::string>().c_str());
            return 0;
        }
        if (!parsed.value("present", false))
            return 1;
        if (parsed.contains("data_b64") && parsed["data_b64"].is_string()) {
            const std::string& b64 = parsed["data_b64"].get_ref<const std::string&>();
            const QByteArray bytes = QByteArray::fromBase64(QByteArray::fromRawData(b64.data(), static_cast<qsizetype>(b64.size())));
            if (!bytes.isEmpty())
                (void)std::fwrite(bytes.constData(), 1, static_cast<std::size_t>(bytes.size()), stdout);
        } else if (parsed.contains("path") && parsed["path"].is_string()) {
            const std::string p = parsed["path"].get<std::string>();
            std::ifstream in(p, std::ios::binary);
            char buf[65536];
            while (in.read(buf, sizeof(buf)) || in.gcount() > 0)
                (void)std::fwrite(buf, 1, static_cast<std::size_t>(in.gcount()), stdout);
            unlink(p.c_str());
        }
    }
    return 0;
}
