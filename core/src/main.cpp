// Anolis Runtime
// Config-based runtime with CLI argument parsing

#include <filesystem>
#include <iostream>
#include <string>

#include "anolis_build_config.hpp"
#include "build_info.hpp"
#include "logging/logger.hpp"
#include "runtime/config.hpp"
#include "runtime/runtime.hpp"
#include "runtime/signal_handler.hpp"
#if ANOLIS_ENABLE_AUTOMATION
#include "automation/node_model.hpp"
#endif

int main(int argc, char **argv) {
    // Parse CLI arguments
    std::string config_path = "anolis-runtime.yaml";  // Default
    bool check_config_only = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];

        if (arg == "--config" && i + 1 < argc) {
            config_path = argv[++i];
        } else if (arg.substr(0, 9) == "--config=") {
            config_path = arg.substr(9);
        } else if (arg == "--check-config" && i + 1 < argc) {
            config_path = argv[++i];
            check_config_only = true;
        } else if (arg == "--help" || arg == "-h") {
            std::cerr << "Usage: anolis-runtime [OPTIONS]\n\n";
            std::cerr << "Options:\n";
            std::cerr << "  --config=PATH         Path to config file (default: anolis-runtime.yaml)\n";
            std::cerr << "  --check-config PATH   Validate config file and exit (0=ok, 1=error)\n";
            std::cerr << "  --dump-node-model     Print the behavior tree node model (XML) and exit\n";
            std::cerr << "  --version, -V         Print version and exit\n";
            std::cerr << "  --help, -h            Show this help\n";
            return 0;
        } else if (arg == "--dump-node-model") {
#if ANOLIS_ENABLE_AUTOMATION
            std::cout << anolis::automation::node_model_xml() << std::flush;
            return std::cout ? 0 : 1;
#else
            std::cerr << "ERROR: no node model: this runtime is built without automation\n";
            return 1;
#endif
        } else if (arg == "--version" || arg == "-V") {
            // The first line stays as it is: install.sh and others read it.
            const auto &build = anolis::build_info();
            std::cout << "anolis-runtime " << build.version << "\n";
            std::cout << "commit " << build.git_sha << (build.dirty ? " (dirty)" : "") << ", build " << build.build_id
                      << "\n";
            return 0;
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            std::cerr << "Use --help for usage information\n";
            return 1;
        }
    }

    // Check if config exists
    if (!std::filesystem::exists(config_path)) {
        // Using cerr here as logger might not be initialized/configured
        std::cerr << "ERROR: Config file not found: " << config_path << "\n";
        std::cerr << "\nCreate a config file or specify path with --config=PATH\n";
        return 1;
    }

    if (!check_config_only) {
        LOG_INFO("Anolis Core Runtime v0 starting...");
        LOG_INFO("Loading config: " + config_path);
    }

    // Load configuration
    anolis::runtime::RuntimeConfig config;
    std::string error;

    if (!anolis::runtime::load_config(config_path, config, error)) {
        if (check_config_only) {
            std::cerr << "ERROR: " << error << "\n";
        } else {
            LOG_ERROR("Failed to load config: " + error);
        }
        return 1;
    }

    if (check_config_only) {
        bool tree_checked = false;
        int unchecked_ports = 0;
        if (!anolis::runtime::check_behavior_tree(config, tree_checked, unchecked_ports, error)) {
            std::cerr << "ERROR: automation.behavior_tree: " << error << "\n";
            return 1;
        }
        if (config.automation.enabled && !tree_checked) {
            std::cout << "Behavior tree not checked: this runtime is built without automation\n";
        }
        if (unchecked_ports > 0) {
            std::cout << "Behavior tree: " << unchecked_ports
                      << " parameter or device port(s) read the blackboard, so were not checked against the "
                         "config\n";
        }
        std::cout << "Config valid: " << config.runtime.name << ", " << config.providers.size() << " provider(s)"
                  << ", port " << config.http.port << "\n";
        return 0;
    }

    // Initialize logger level
    anolis::logging::Logger::set_level(anolis::logging::string_to_level(config.logging.level));

    // Before any provider is started, so a stop during startup shuts down what
    // is up by then (#559).
    anolis::runtime::SignalHandler::install();

    {
        // Create and initialize runtime
        anolis::runtime::Runtime runtime(config);

        if (runtime.initialize(error)) {
            LOG_INFO("Runtime Ready");
            LOG_INFO("  Providers: " << config.providers.size());
            LOG_INFO("  Devices: " << runtime.get_registry().device_count());
            LOG_INFO("  Polling: " << config.polling.interval_ms << "ms");

            // Run main loop (blocking)
            runtime.run();
        } else if (anolis::runtime::SignalHandler::is_shutdown_requested()) {
            // Whatever ended it: a provider that got the same signal can fail first.
            LOG_INFO("Signal received during startup, stopping: " << error);
        } else {
            LOG_ERROR("Runtime initialization failed: " + error);
            return 1;
        }
    }  // ~Runtime() runs the shutdown: the providers are stopped by here (#1060)

    LOG_INFO("Shutdown complete");
    return 0;
}
