#include "plasma/config_store.hpp"
#include "shared/config.hpp"
#include "shared/translate_engine.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

using Json = nlohmann::json;

std::atomic_bool g_cancelled{false};

void handleSignal(int) {
    g_cancelled.store(true, std::memory_order_relaxed);
}

void printUsage() {
    std::printf(
        "PlasmaCapture Translation CLI (Free Google Translate + Offline CTranslate2 NLLB-200 / Local Ollama / Command)\n\n"
        "Usage:\n"
        "  plasmacapture-translate status [--json] [--engine auto|google|ctranslate2|ollama|command]\n"
        "      Show active translation engine, offline model status, and paths\n"
        "  plasmacapture-translate languages\n"
        "      List supported language codes and NLLB-200 tags\n"
        "  plasmacapture-translate install-model [--model nllb-600m|nllb-1.3b]\n"
        "      Download & SHA-256 verify the offline NLLB-200 model into user data dir\n"
        "  plasmacapture-translate text [--from SRC] [--to TGT] [--engine ENG] [--model MODEL] [--json] [TEXT|-]\n"
        "      Translate text (or stdin when '-' or omitted); ENG = auto|google|ctranslate2|ollama|command\n"
        "  plasmacapture-translate probe [--engine auto|google|ctranslate2|ollama|command] [--model MODEL]\n"
        "      Verify translation end-to-end with sample EN->TR & TR->EN phrases\n");
}

int cmdStatus(const hyprcapture::TranslateConfig& cfg, bool asJson) {
    const auto st = hyprcapture::queryTranslateStatus(cfg);
    if (asJson) {
        const Json out{
            {"available", st.available},
            {"modelInstalled", st.modelInstalled},
            {"canInstallModel", st.canInstallModel},
            {"resolvedEngine", st.resolvedEngine},
            {"configuredEngine", cfg.engine},
            {"mode", cfg.mode},
            {"activeModel", st.activeModel},
            {"configuredModel", cfg.model},
            {"modelPath", st.modelPath},
            {"downloadBytes", st.downloadBytes},
            {"sourceLanguage", cfg.sourceLanguage},
            {"targetLanguage", cfg.targetLanguage},
            {"ollamaUrl", cfg.ollamaUrl},
            {"detail", st.detail},
        };
        std::printf("%s\n", out.dump(2).c_str());
        return 0;
    }
    std::printf("Mode:            %s\n", cfg.mode.c_str());
    std::printf("Available:       %s\n", st.available ? "yes" : "no");
    std::printf("Engine:          %s (configured: %s)\n", st.resolvedEngine.c_str(), cfg.engine.c_str());
    std::printf("Model:           %s (installed: %s)\n", st.activeModel.c_str(), st.modelInstalled ? "yes" : "no");
    std::printf("Model path:      %s\n", st.modelPath.c_str());
    if (!st.modelInstalled && st.canInstallModel && st.downloadBytes > 0) {
        std::printf("Download size:   %.1f MiB (SHA-256 verified)\n", static_cast<double>(st.downloadBytes) / (1024.0 * 1024.0));
    }
    std::printf("Languages:       %s -> %s\n", cfg.sourceLanguage.c_str(), cfg.targetLanguage.c_str());
    std::printf("Detail:          %s\n", st.detail.c_str());
    return 0;
}

int cmdLanguages() {
    for (const auto& lang : hyprcapture::supportedTranslateLanguages()) {
        std::printf("%-6s %-10s %-12s %s\n",
                    lang.code.c_str(),
                    lang.nllbCode.empty() ? "-" : lang.nllbCode.c_str(),
                    lang.englishName.c_str(),
                    lang.nativeName.c_str());
    }
    return 0;
}

int cmdInstall(hyprcapture::TranslateConfig cfg, int argc, char** argv) {
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if ((arg == "--model" || arg == "-m") && i + 1 < argc) {
            std::string err;
            if (!hyprcapture::setTranslateConfigValue(cfg, "translate_model", argv[++i], err)) {
                std::fprintf(stderr, "plasmacapture-translate: %s\n", err.c_str());
                return 64;
            }
        } else if (arg == "--model-dir" && i + 1 < argc) {
            std::string err;
            if (!hyprcapture::setTranslateConfigValue(cfg, "translate_model_dir", argv[++i], err)) {
                std::fprintf(stderr, "plasmacapture-translate: %s\n", err.c_str());
                return 64;
            }
        } else {
            std::fprintf(stderr, "plasmacapture-translate install-model: unknown argument '%s'\n", arg.c_str());
            return 64;
        }
    }

    int lastPct = -1;
    std::string lastFile;
    std::string err;
    const bool ok = hyprcapture::installTranslateModel(
        cfg,
        err,
        [&](std::uint64_t done, std::uint64_t total, std::string_view file) {
            const int pct = total > 0 ? static_cast<int>((done * 100ULL) / total) : 0;
            if (pct != lastPct || file != lastFile) {
                lastPct = pct;
                lastFile = std::string(file);
                std::fprintf(stderr, "\rDownloading %s: %3d%% (%.1f / %.1f MiB)   ",
                             lastFile.empty() ? "model" : lastFile.c_str(),
                             pct,
                             static_cast<double>(done) / (1024.0 * 1024.0),
                             static_cast<double>(total) / (1024.0 * 1024.0));
                std::fflush(stderr);
            }
        },
        &g_cancelled);
    std::fprintf(stderr, "\n");
    if (!ok) {
        std::fprintf(stderr, "plasmacapture-translate: %s\n", err.c_str());
        return 1;
    }
    const auto st = hyprcapture::queryTranslateStatus(cfg);
    std::printf("Installed %s (SHA-256 verified) at %s\n", st.activeModel.c_str(), st.modelPath.c_str());
    return 0;
}

int cmdText(hyprcapture::TranslateConfig cfg, int argc, char** argv) {
    hyprcapture::TranslateRequest req;
    bool asJson = false;
    bool readStdin = false;
    std::vector<std::string> positional;

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        std::string err;
        if ((arg == "--from" || arg == "-s" || arg == "--source") && i + 1 < argc) {
            req.sourceLanguage = argv[++i];
        } else if ((arg == "--to" || arg == "-t" || arg == "--target") && i + 1 < argc) {
            req.targetLanguage = argv[++i];
        } else if ((arg == "--engine" || arg == "-e") && i + 1 < argc) {
            if (!hyprcapture::setTranslateConfigValue(cfg, "translate_engine", argv[++i], err)) {
                std::fprintf(stderr, "plasmacapture-translate: %s\n", err.c_str());
                return 64;
            }
        } else if ((arg == "--model" || arg == "-m") && i + 1 < argc) {
            if (!hyprcapture::setTranslateConfigValue(cfg, "translate_model", argv[++i], err)) {
                std::fprintf(stderr, "plasmacapture-translate: %s\n", err.c_str());
                return 64;
            }
        } else if (arg == "--json") {
            asJson = true;
        } else if (arg == "-") {
            readStdin = true;
        } else {
            positional.push_back(arg);
        }
    }

    std::string inputText;
    if (readStdin || positional.empty()) {
        std::ostringstream ss;
        ss << std::cin.rdbuf();
        inputText = ss.str();
        while (!inputText.empty() && inputText.back() == '\n')
            inputText.pop_back();
    } else {
        for (std::size_t i = 0; i < positional.size(); ++i) {
            if (i > 0) inputText.push_back(' ');
            inputText += positional[i];
        }
    }

    if (inputText.empty()) {
        std::fprintf(stderr, "plasmacapture-translate text: empty input\n");
        return 64;
    }

    req.texts.push_back(inputText);
    const auto resp = hyprcapture::runTranslation(cfg, req, &g_cancelled);
    if (asJson) {
        const Json out{
            {"ok", resp.ok},
            {"translations", resp.translations},
            {"detectedSourceLanguage", resp.detectedSourceLanguage},
            {"resolvedTargetLanguage", resp.resolvedTargetLanguage},
            {"engineUsed", resp.engineUsed},
            {"elapsedMs", resp.elapsedMs},
            {"modelMissing", resp.modelMissing},
            {"error", resp.error},
        };
        std::printf("%s\n", out.dump(2).c_str());
        return resp.ok ? 0 : 1;
    }
    if (!resp.ok) {
        std::fprintf(stderr, "plasmacapture-translate: %s\n", resp.error.c_str());
        return resp.modelMissing ? 2 : 1;
    }
    for (const auto& t : resp.translations)
        std::printf("%s\n", t.c_str());
    return 0;
}

int cmdProbe(hyprcapture::TranslateConfig cfg, int argc, char** argv) {
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        std::string err;
        if ((arg == "--engine" || arg == "-e") && i + 1 < argc) {
            if (!hyprcapture::setTranslateConfigValue(cfg, "translate_engine", argv[++i], err)) {
                std::fprintf(stderr, "plasmacapture-translate: %s\n", err.c_str());
                return 64;
            }
        } else if ((arg == "--model" || arg == "-m") && i + 1 < argc) {
            if (!hyprcapture::setTranslateConfigValue(cfg, "translate_model", argv[++i], err)) {
                std::fprintf(stderr, "plasmacapture-translate: %s\n", err.c_str());
                return 64;
            }
        } else {
            std::fprintf(stderr, "plasmacapture-translate probe: unknown argument '%s'\n", arg.c_str());
            return 64;
        }
    }

    const auto st = hyprcapture::queryTranslateStatus(cfg);
    if (!st.available) {
        std::fprintf(stderr, "Probe failed: %s\n", st.detail.c_str());
        if (st.canInstallModel && !st.modelInstalled)
            std::fprintf(stderr, "Run `plasmacapture-translate install-model` to install the verified offline model.\n");
        return 2;
    }

    hyprcapture::TranslateRequest reqEnTr;
    reqEnTr.texts = {"Hello, world! Translation works smoothly."};
    reqEnTr.sourceLanguage = "eng";
    reqEnTr.targetLanguage = "tur";
    const auto r1 = hyprcapture::runTranslation(cfg, reqEnTr, &g_cancelled);
    if (!r1.ok || r1.translations.empty()) {
        std::fprintf(stderr, "Probe EN->TR failed: %s\n", r1.error.c_str());
        return 1;
    }

    hyprcapture::TranslateRequest reqTrEn;
    reqTrEn.texts = {"Merhaba dünya! Çeviri sorunsuz çalışıyor."};
    reqTrEn.sourceLanguage = "tur";
    reqTrEn.targetLanguage = "eng";
    const auto r2 = hyprcapture::runTranslation(cfg, reqTrEn, &g_cancelled);
    if (!r2.ok || r2.translations.empty()) {
        std::fprintf(stderr, "Probe TR->EN failed: %s\n", r2.error.c_str());
        return 1;
    }

    const std::string modelLabel = (r1.engineUsed == "google") ? "google-translate"
        : (r1.engineUsed == "ctranslate2" ? (cfg.model.empty() ? "nllb-600m" : cfg.model) : st.activeModel);
    std::printf("Engine: %s (%s)\n", r1.engineUsed.c_str(), modelLabel.c_str());
    std::printf("EN->TR (%lld ms): %s\n", static_cast<long long>(r1.elapsedMs), r1.translations[0].c_str());
    std::printf("TR->EN (%lld ms): %s\n", static_cast<long long>(r2.elapsedMs), r2.translations[0].c_str());
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);
    std::signal(SIGPIPE, SIG_IGN);

    if (argc < 2) {
        printUsage();
        return 0;
    }
    const std::string cmd = argv[1];
    if (cmd == "-h" || cmd == "--help" || cmd == "help") {
        printUsage();
        return 0;
    }

    const auto daemonCfg = hyprcapture::plasma::loadDaemonConfig();
    const auto& cfg = daemonCfg.defaults.translate;

    int rc = 0;
    if (cmd == "status") {
        auto statusCfg = cfg;
        bool asJson = false;
        for (int i = 2; i < argc; ++i) {
            const std::string arg = argv[i];
            std::string err;
            if (arg == "--json") {
                asJson = true;
            } else if ((arg == "--engine" || arg == "-e") && i + 1 < argc) {
                if (!hyprcapture::setTranslateConfigValue(statusCfg, "translate_engine", argv[++i], err)) {
                    std::fprintf(stderr, "plasmacapture-translate: %s\n", err.c_str());
                    return 64;
                }
            }
        }
        rc = cmdStatus(statusCfg, asJson);
    } else if (cmd == "languages") {
        rc = cmdLanguages();
    } else if (cmd == "install-model" || cmd == "install") {
        rc = cmdInstall(cfg, argc, argv);
    } else if (cmd == "text") {
        rc = cmdText(cfg, argc, argv);
    } else if (cmd == "probe") {
        rc = cmdProbe(cfg, argc, argv);
    } else {
        std::fprintf(stderr, "plasmacapture-translate: unknown command '%s'\n", cmd.c_str());
        printUsage();
        rc = 64;
    }

    hyprcapture::releaseTranslateCache();
    return rc;
}
