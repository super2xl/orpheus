/**
 * MCP Server Implementation - Core Infrastructure
 *
 * This file contains the core MCP server infrastructure:
 * - Constructor/destructor
 * - Configuration management
 * - Route setup
 * - Helper functions
 *
 * Handler implementations are in separate files:
 * - mcp_handlers_introspection.cpp
 * - mcp_handlers_bookmarks.cpp
 * - mcp_handlers_memory.cpp
 * - mcp_handlers_scan.cpp
 * - mcp_handlers_analysis.cpp
 * - mcp_handlers_emulation.cpp
 * - mcp_handlers_rtti.cpp
 * - mcp_handlers_telemetry.cpp
 *
 * IMPORTANT: When adding new routes/endpoints, remember to also update:
 *   orpheus\mcp_bridge.js
 * The bridge file defines the MCP tool schemas that Claude uses.
 */

#include "mcp_server.h"
#include "core/orpheus_core.h"
#include "core/dma_interface.h"
#include "core/runtime_manager.h"
#include "emulation/emulator.h"  // Required for unique_ptr destructor
#include "utils/logger.h"
#include "version.h"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <random>
#include <sstream>
#include <iomanip>
#include <fstream>
#include <filesystem>

using json = nlohmann::json;

namespace orpheus::mcp {

// ============================================================================
// Constructor / Destructor
// ============================================================================

MCPServer::MCPServer(OrpheusCore* core)
    : core_(core) {
}

MCPServer::~MCPServer() {
    Stop();
}

// ============================================================================
// Configuration Management
// ============================================================================

std::string MCPServer::GenerateApiKey() {
    // Use std::random_device directly for cryptographic randomness
    // On Linux, this uses /dev/urandom. On Windows, it uses CryptGenRandom.
    std::random_device rd;

    std::stringstream ss;
    ss << "oph_";

    // Generate 32 random bytes (256 bits) using random_device directly
    // random_device returns 32-bit values, so we need 8 calls for 256 bits
    for (int i = 0; i < 8; i++) {
        ss << std::hex << std::setw(8) << std::setfill('0') << rd();
    }

    return ss.str();
}

std::string MCPServer::GetDefaultConfigPath() {
    auto config_dir = RuntimeManager::Instance().GetConfigDirectory();
    return (config_dir / "mcp_config.json").string();
}

bool MCPServer::SaveConfig(const MCPConfig& config, const std::string& filepath) {
    std::string actual_path = filepath.empty() ? GetDefaultConfigPath() : filepath;
    try {
        json j;
        j["enabled"] = config.enabled;
        j["port"] = config.port;
        j["api_key"] = config.api_key;
        j["require_auth"] = config.require_auth;
        j["bind_address"] = config.bind_address;
        j["allow_read"] = config.allow_read;
        j["allow_write"] = config.allow_write;
        j["allow_scan"] = config.allow_scan;
        j["allow_dump"] = config.allow_dump;
        j["allow_disasm"] = config.allow_disasm;
        j["allow_emu"] = config.allow_emu;
        j["allow_rtti"] = config.allow_rtti;

        std::ofstream file(actual_path);
        if (!file.is_open()) {
            LOG_ERROR("Failed to open config file for writing: {}", actual_path);
            return false;
        }

        file << j.dump(4);
        file.close();

        LOG_INFO("MCP config saved to {}", actual_path);
        return true;
    } catch (const std::exception& e) {
        LOG_ERROR("Failed to save MCP config: {}", e.what());
        return false;
    }
}

bool MCPServer::LoadConfig(MCPConfig& config, const std::string& filepath) {
    std::string actual_path = filepath.empty() ? GetDefaultConfigPath() : filepath;
    try {
        std::ifstream file(actual_path);
        if (!file.is_open()) {
            LOG_WARN("MCP config file not found: {}", actual_path);
            return false;
        }

        json j;
        file >> j;
        file.close();

        config.enabled = j.value("enabled", false);
        config.port = static_cast<uint16_t>(j.value("port", 8765));
        config.api_key = j.value("api_key", "");
        config.require_auth = j.value("require_auth", true);
        config.bind_address = j.value("bind_address", "127.0.0.1");
        config.allow_read = j.value("allow_read", true);
        config.allow_write = j.value("allow_write", false);
        config.allow_scan = j.value("allow_scan", true);
        config.allow_dump = j.value("allow_dump", true);
        config.allow_disasm = j.value("allow_disasm", true);
        config.allow_emu = j.value("allow_emu", true);
        config.allow_rtti = j.value("allow_rtti", true);

        LOG_INFO("MCP config loaded from {}", filepath);
        return true;
    } catch (const std::exception& e) {
        LOG_ERROR("Failed to load MCP config: {}", e.what());
        return false;
    }
}

bool MCPServer::ValidateAuth(const std::string& provided_key) const {
    if (!config_.require_auth) {
        return true;
    }

    // Constant-time comparison to prevent timing attacks
    // Always compare full length regardless of where mismatch occurs
    const std::string& expected = config_.api_key;
    if (provided_key.size() != expected.size()) {
        // Still do a dummy comparison to maintain constant time
        volatile int dummy = 0;
        for (size_t i = 0; i < expected.size(); i++) {
            dummy |= expected[i];
        }
        (void)dummy;
        return false;
    }

    volatile int result = 0;
    for (size_t i = 0; i < provided_key.size(); i++) {
        result |= provided_key[i] ^ expected[i];
    }
    return result == 0;
}

void MCPServer::SetConfig(const MCPConfig& config) {
    config_ = config;
}

// ============================================================================
// Response Helpers
// ============================================================================

std::string MCPServer::CreateErrorResponse(const std::string& error) {
    json response;
    response["success"] = false;
    response["error"] = error;
    return response.dump();
}

std::string MCPServer::CreateSuccessResponse(const std::string& data) {
    json response;
    response["success"] = true;
    response["data"] = json::parse(data);
    return response.dump();
}

// ============================================================================
// Address Formatting Helpers
// ============================================================================

MCPServer::AddressContext MCPServer::ResolveAddressContext(uint32_t pid, uint64_t address) {
    AddressContext ctx;

    std::lock_guard<std::mutex> lock(modules_mutex_);

    // Refresh cache if needed
    if (cached_modules_pid_ != pid) {
        auto* dma = core_->GetDMA();
        if (dma && dma->IsConnected()) {
            cached_modules_ = dma->GetModuleList(pid);
            cached_modules_pid_ = pid;
        }
    }

    // Find containing module
    for (const auto& mod : cached_modules_) {
        if (address >= mod.base_address && address < mod.base_address + mod.size) {
            ctx.module_name = mod.name;
            ctx.module_base = mod.base_address;
            ctx.offset = address - mod.base_address;
            ctx.resolved = true;
            break;
        }
    }

    return ctx;
}

std::string MCPServer::FormatAddress(uint64_t address) {
    std::stringstream ss;
    ss << "0x" << std::hex << std::uppercase << address;
    return ss.str();
}

std::string MCPServer::FormatAddressWithContext(uint32_t pid, uint64_t address) {
    auto ctx = ResolveAddressContext(pid, address);
    if (ctx.resolved) {
        std::stringstream ss;
        ss << ctx.module_name << "+0x" << std::hex << ctx.offset;
        return ss.str();
    }
    return FormatAddress(address);
}

// ============================================================================
// Route Setup
// ============================================================================

void MCPServer::SetupRoutes() {
    auto* server = http_server_.get();

    // CORS + Authentication middleware
    server->set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
        // Add CORS headers to ALL responses
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        res.set_header("Access-Control-Allow-Headers", "Content-Type, Authorization, X-API-Key");

        // Handle CORS preflight
        if (req.method == "OPTIONS") {
            res.status = 204;
            return httplib::Server::HandlerResponse::Handled;
        }

        // Auth check (skip for health endpoint — must be public for connectivity checks)
        if (config_.require_auth && req.path != "/health") {
            auto auth = req.get_header_value("Authorization");
            if (auth.empty() || !auth.starts_with("Bearer ")) {
                res.status = 401;
                res.set_content(CreateErrorResponse("Missing or invalid Authorization header"), "application/json");
                return httplib::Server::HandlerResponse::Handled;
            }

            std::string provided_key = auth.substr(7);
            if (!ValidateAuth(provided_key)) {
                res.status = 403;
                res.set_content(CreateErrorResponse("Invalid API key"), "application/json");
                return httplib::Server::HandlerResponse::Handled;
            }
        }
        return httplib::Server::HandlerResponse::Unhandled;
    });

    // Safety net: any handler that throws returns a JSON error instead of a bare,
    // body-less HTTP 500 (which MCP clients report as "Invalid JSON response").
    server->set_exception_handler([this](const httplib::Request& req, httplib::Response& res, std::exception_ptr ep) {
        std::string msg = "Internal error";
        try {
            if (ep) std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            msg = e.what();
        } catch (...) {
        }
        LOG_WARN("Unhandled exception in {}: {}", req.path, msg);
        res.status = 500;
        res.set_content(CreateErrorResponse(msg), "application/json");
    });

    // Helper macros for registering routes with permission checks
    // Eliminates repetitive boilerplate for each endpoint
    #define ROUTE_POST(path, handler) \
        server->Post(path, [this](const httplib::Request& req, httplib::Response& res) { \
            res.set_content(handler(req.body), "application/json"); \
        })

    #define ROUTE_POST_PERM(path, perm, perm_name, handler) \
        server->Post(path, [this](const httplib::Request& req, httplib::Response& res) { \
            if (!config_.perm) { \
                res.status = 403; \
                res.set_content(CreateErrorResponse(perm_name " operations disabled"), "application/json"); \
                return; \
            } \
            res.set_content(handler(req.body), "application/json"); \
        })

    #define ROUTE_GET(path, handler) \
        server->Get(path, [this](const httplib::Request& req, httplib::Response& res) { \
            res.set_content(handler(req.body), "application/json"); \
        })

    // Health check with version info
    server->Get("/health", [](const httplib::Request&, httplib::Response& res) {
        json response;
        response["status"] = "ok";
        response["service"] = "Orpheus MCP Server";
        response["version"] = orpheus::version::VERSION;
        response["version_full"] = orpheus::version::VERSION_FULL;
        response["git_hash"] = orpheus::version::GIT_HASH_SHORT;
        response["build_date"] = orpheus::version::BUILD_DATE;
        response["platform"] = orpheus::version::PLATFORM;
        res.set_content(response.dump(), "application/json");
    });

    // Dedicated version endpoint with full details
    server->Get("/version", [](const httplib::Request&, httplib::Response& res) {
        json response;
        response["version"] = orpheus::version::VERSION;
        response["version_full"] = orpheus::version::VERSION_FULL;
        response["version_major"] = orpheus::version::VERSION_MAJOR;
        response["version_minor"] = orpheus::version::VERSION_MINOR;
        response["version_patch"] = orpheus::version::VERSION_PATCH;
        response["git_hash"] = orpheus::version::GIT_HASH;
        response["git_hash_short"] = orpheus::version::GIT_HASH_SHORT;
        response["git_branch"] = orpheus::version::GIT_BRANCH;
        response["git_dirty"] = orpheus::version::GIT_DIRTY;
        response["build_date"] = orpheus::version::BUILD_DATE;
        response["build_timestamp"] = orpheus::version::BUILD_TIMESTAMP;
        response["platform"] = orpheus::version::PLATFORM;
        response["build_info"] = orpheus::version::GetBuildInfo();
        res.set_content(response.dump(), "application/json");
    });

    // DMA connection management — runs on a background thread to avoid blocking the HTTP server
    server->Post("/tools/connect_dma", [this](const httplib::Request& req, httplib::Response& res) {
        json body;
        try { body = json::parse(req.body); } catch (...) { body = json::object(); }

        // Accept only a string device_type; a non-string (number/bool) would make
        // body.value() throw a json type_error. Default to the FPGA device.
        std::string device_type = "fpga";
        if (body.contains("device_type") && body["device_type"].is_string()) {
            device_type = body["device_type"].get<std::string>();
        }

        auto* dma = core_->GetDMA();
        if (!dma) {
            res.set_content(CreateErrorResponse("DMA interface not available"), "application/json");
            return;
        }

        // A dump path (anything but the FPGA device) that doesn't exist should fail
        // fast with a clear message, instead of handing a bad path to LeechCore and
        // surfacing the FPGA-worded hardware error.
        if (device_type != "fpga") {
            std::error_code ec;
            if (!std::filesystem::exists(device_type, ec) || ec) {
                res.set_content(CreateErrorResponse(
                    "Memory dump not found: '" + device_type + "'. Pass the full path to a physical memory image (raw / DumpIt / .vmem / crash dump)."),
                    "application/json");
                return;
            }
        }

        if (dma->IsConnected()) {
            json response;
            response["success"] = true;
            response["message"] = "Already connected";
            response["device_type"] = dma->GetDeviceType();
            res.set_content(response.dump(), "application/json");
            return;
        }

        // Prevent double-connect races
        if (dma_connecting_.load()) {
            json response;
            response["success"] = false;
            response["error"] = "Already connecting";
            response["connecting"] = true;
            res.set_content(response.dump(), "application/json");
            return;
        }

        // Join previous thread if it finished
        if (dma_connect_thread_.joinable()) {
            dma_connect_thread_.join();
        }

        // Clear any previous error before starting
        {
            std::lock_guard<std::mutex> lock(dma_error_mutex_);
            dma_last_error_.clear();
        }

        // Launch connection on tracked background thread — DMA init can take 5-30 seconds
        dma_connecting_.store(true);
        auto* dma_ptr = dma;
        dma_connect_thread_ = std::thread([this, dma_ptr, device_type]() {
            LOG_INFO("DMA connection starting ({})", device_type);
            if (dma_ptr->Initialize(device_type)) {
                LOG_INFO("DMA connected: {}", dma_ptr->GetDeviceType());
                std::lock_guard<std::mutex> lock(dma_error_mutex_);
                dma_last_error_.clear();
            } else {
                // Device-aware failure message. The core's GetLastError() is worded
                // for FPGA hardware, so for a dump path we lead with dump-specific
                // guidance rather than telling the user to check their FPGA.
                std::string error_msg;
                if (device_type == "fpga") {
                    error_msg = dma_ptr->GetLastError();
                    if (error_msg.empty()) {
                        error_msg = "Failed to connect — check FPGA hardware and USB connection";
                    }
                } else {
                    error_msg = "Failed to open '" + device_type + "' — check that it is a full physical memory dump (raw/DumpIt/.vmem/crash), not a process minidump";
                }
                LOG_WARN("DMA connection failed ({}): {}", device_type, error_msg);
                std::lock_guard<std::mutex> lock(dma_error_mutex_);
                dma_last_error_ = error_msg;
            }
            dma_connecting_.store(false);
        });

        // Return immediately — frontend polls dma_status to check when it's done
        json response;
        response["success"] = true;
        response["message"] = "Connecting...";
        response["connecting"] = true;
        res.set_content(response.dump(), "application/json");
    });

    server->Post("/tools/disconnect_dma", [this](const httplib::Request&, httplib::Response& res) {
        auto* dma = core_->GetDMA();
        if (dma && dma->IsConnected()) {
            dma->Close();
        }
        json response;
        response["success"] = true;
        response["message"] = "Disconnected";
        res.set_content(response.dump(), "application/json");
    });

    // MCP info endpoint — returns server configuration for MCP client integration
    // This endpoint is behind auth, so it's safe to expose the API key here
    server->Get("/tools/mcp_info", [this](const httplib::Request&, httplib::Response& res) {
        json response;
        response["port"] = config_.port;
        response["url"] = "http://" + config_.bind_address + ":" + std::to_string(config_.port);
        response["auth_required"] = true;
        response["api_key"] = config_.api_key;
        response["auth_note"] = "Use this API key in MCP client configuration";
        res.set_content(response.dump(), "application/json");
    });

    // DMA status
    server->Get("/tools/dma_status", [this](const httplib::Request&, httplib::Response& res) {
        auto* dma = core_->GetDMA();
        json response;
        response["connected"] = dma && dma->IsConnected();
        response["connecting"] = dma_connecting_.load();
        if (dma && dma->IsConnected()) {
            response["device_type"] = dma->GetDeviceType();
        }
        {
            std::lock_guard<std::mutex> lock(dma_error_mutex_);
            if (!dma_last_error_.empty()) {
                response["error"] = dma_last_error_;
            }
        }
        res.set_content(response.dump(), "application/json");
    });

    // Getting started: orient an AI client on the Orpheus reverse-engineering
    // workflow. Works with or without a DMA connection so it can be called first.
    server->Get("/tools/getting_started", [this](const httplib::Request&, httplib::Response& res) {
        auto* dma = core_->GetDMA();
        bool connected = dma && dma->IsConnected();
        static const char* kGuide = R"GUIDE(# Orpheus — reverse-engineer a target with these tools

Orpheus reads a target's memory (live via DMA, or a memory dump) and exposes analysis
tools over MCP. You, the AI assistant, drive them. Follow this golden path:

1. ORIENT — `dma_status` (connected?). If not, `connect_dma`. Then `get_processes` to
   find the target pid, and `get_modules(pid)` for its modules and base addresses.
2. LOCATE — find the address you care about:
   - Value that changes (health, ammo, score): `memory_snapshot` → let it change →
     `memory_snapshot` again → `memory_diff` to see which addresses moved. Repeat to narrow.
   - Code/data pattern: `scan_pattern` (IDA-style, wildcards) or `scan_strings` for nearby
     text, then `find_xrefs` to reach the code that uses it.
   - Pointer to it: `resolve_pointer` (base + offsets); `evaluate_expression` understands
     `module.dll+0x1234`, `[[base]+0x10]+0x20`.
3. UNDERSTAND — at a code address: `disassemble` for instructions, `decompile` (Ghidra) for
   pseudocode, `build_cfg` for control flow. `recover_functions` / `get_function_at` /
   `find_function_bounds` for boundaries. C++ objects: `rtti_scan` / `rtti_parse_vtable`
   recover class names and vtables.
4. VERIFY — `read_memory` to confirm a value/pointer; `emu_create` + `emu_run` to execute a
   function in isolation without touching the target. `bookmark_*` to save what you've found.
5. ACT (optional, needs Write permission) — `write_memory` (type-aware) to change a value;
   `generate_signature` to make a pattern that survives target updates.

Rules of thumb:
- Static value → `scan_pattern`. Dynamic value → snapshot + `memory_diff`. Code behind a
  value → `find_xrefs`. Object layout → `rtti_*`.
- Prefer signatures over absolute addresses so findings survive an update.
- Re-read fresh; targets move. If every per-process tool errors, the session is stale:
  `disconnect_dma` then `connect_dma`.
- Read/scan/analyze are enabled by default; write and emulation are toggled in Settings.)GUIDE";
        json response;
        response["guide"] = kGuide;
        response["dma_connected"] = connected;
        response["suggested_next"] = connected
            ? "Call get_processes to find your target, then get_modules(pid)."
            : "Call connect_dma to attach to the device (or load a memory dump), then get_processes.";
        res.set_content(response.dump(), "application/json");
    });

    // Core tool endpoints (no permission check)
    ROUTE_GET("/tools/processes", HandleGetProcesses);
    ROUTE_POST("/tools/modules", HandleGetModules);
    ROUTE_POST("/tools/memory_regions", HandleGetMemoryRegions);

    // Memory operations
    ROUTE_POST_PERM("/tools/read_memory", allow_read, "Read", HandleReadMemory);
    ROUTE_POST_PERM("/tools/write_memory", allow_write, "Write", HandleWriteMemory);
    ROUTE_POST_PERM("/tools/resolve_pointer", allow_read, "Read", HandleResolvePointerChain);

    // Memory cache control
    ROUTE_GET("/tools/cache_stats", HandleCacheStats);
    ROUTE_POST("/tools/cache_config", HandleCacheConfig);
    ROUTE_POST("/tools/cache_clear", HandleCacheClear);

    // Scan operations (sync and async variants)
    ROUTE_POST_PERM("/tools/scan_pattern", allow_scan, "Scan", HandleScanPattern);
    ROUTE_POST_PERM("/tools/scan_pattern_async", allow_scan, "Scan", HandleScanPatternAsync);
    ROUTE_POST_PERM("/tools/scan_strings", allow_scan, "Scan", HandleScanStrings);
    ROUTE_POST_PERM("/tools/scan_strings_async", allow_scan, "Scan", HandleScanStringsAsync);
    ROUTE_POST_PERM("/tools/find_xrefs", allow_scan, "Scan", HandleFindXrefs);

    // Disassembly, decompile & dump
    ROUTE_POST_PERM("/tools/disassemble", allow_disasm, "Disassembly", HandleDisassemble);
    ROUTE_POST_PERM("/tools/decompile", allow_disasm, "Decompile", HandleDecompile);
    ROUTE_POST_PERM("/tools/dump_module", allow_dump, "Dump", HandleDumpModule);
    ROUTE_POST_PERM("/tools/generate_signature", allow_disasm, "Signature", HandleGenerateSignature);

    // Memory diff engine
    ROUTE_POST_PERM("/tools/memory_snapshot", allow_read, "Memory", HandleMemorySnapshot);
    ROUTE_POST("/tools/memory_snapshot_list", HandleMemorySnapshotList);
    ROUTE_POST("/tools/memory_snapshot_delete", HandleMemorySnapshotDelete);
    ROUTE_POST_PERM("/tools/memory_diff", allow_read, "Memory", HandleMemoryDiff);

    // RTTI analysis
    ROUTE_POST_PERM("/tools/rtti_parse_vtable", allow_rtti, "RTTI", HandleRTTIParseVTable);
    ROUTE_POST_PERM("/tools/rtti_scan", allow_rtti, "RTTI", HandleRTTIScan);
    ROUTE_POST_PERM("/tools/rtti_scan_module", allow_rtti, "RTTI", HandleRTTIScanModule);
    ROUTE_POST_PERM("/tools/rtti_cache_list", allow_rtti, "RTTI", HandleRTTICacheList);
    ROUTE_POST_PERM("/tools/rtti_cache_query", allow_rtti, "RTTI", HandleRTTICacheQuery);
    ROUTE_POST_PERM("/tools/rtti_cache_get", allow_rtti, "RTTI", HandleRTTICacheGet);
    ROUTE_POST_PERM("/tools/rtti_cache_clear", allow_rtti, "RTTI", HandleRTTICacheClear);
    ROUTE_POST_PERM("/tools/read_vtable", allow_rtti, "RTTI", HandleReadVTable);

    // Emulation
    ROUTE_POST_PERM("/tools/emu_create", allow_emu, "Emulation", HandleEmuCreate);
    ROUTE_POST_PERM("/tools/emu_destroy", allow_emu, "Emulation", HandleEmuDestroy);
    ROUTE_POST_PERM("/tools/emu_map_module", allow_emu, "Emulation", HandleEmuMapModule);
    ROUTE_POST_PERM("/tools/emu_map_region", allow_emu, "Emulation", HandleEmuMapRegion);
    ROUTE_POST_PERM("/tools/emu_set_registers", allow_emu, "Emulation", HandleEmuSetRegisters);
    ROUTE_POST_PERM("/tools/emu_get_registers", allow_emu, "Emulation", HandleEmuGetRegisters);
    ROUTE_POST_PERM("/tools/emu_run", allow_emu, "Emulation", HandleEmuRun);
    ROUTE_POST_PERM("/tools/emu_run_instructions", allow_emu, "Emulation", HandleEmuRunInstructions);
    ROUTE_POST_PERM("/tools/emu_reset", allow_emu, "Emulation", HandleEmuReset);

    // Bookmarks (no permission check - always available)
    ROUTE_GET("/tools/bookmarks", HandleBookmarkList);
    ROUTE_POST("/tools/bookmarks/add", HandleBookmarkAdd);
    ROUTE_POST("/tools/bookmarks/remove", HandleBookmarkRemove);
    ROUTE_POST("/tools/bookmarks/update", HandleBookmarkUpdate);

    // Function recovery
    ROUTE_POST_PERM("/tools/recover_functions", allow_disasm, "Analysis", HandleRecoverFunctions);
    ROUTE_POST_PERM("/tools/get_function_at", allow_disasm, "Analysis", HandleGetFunctionAt);
    ROUTE_POST_PERM("/tools/get_function_containing", allow_disasm, "Analysis", HandleGetFunctionContaining);
    ROUTE_POST_PERM("/tools/find_function_bounds", allow_read, "Analysis", HandleFindFunctionBounds);

    // CFG analysis
    ROUTE_POST_PERM("/tools/build_cfg", allow_disasm, "Analysis", HandleBuildCFG);
    ROUTE_POST_PERM("/tools/get_cfg_node", allow_disasm, "Analysis", HandleGetCFGNode);

    // Expression evaluation
    ROUTE_POST_PERM("/tools/evaluate_expression", allow_read, "Utility", HandleEvaluateExpression);

    // Task management (always allowed - no special permissions needed)
    ROUTE_POST("/tools/task_status", HandleTaskStatus);
    ROUTE_POST("/tools/task_cancel", HandleTaskCancel);
    ROUTE_POST("/tools/task_list", HandleTaskList);
    ROUTE_POST("/tools/task_cleanup", HandleTaskCleanup);

    // Telemetry control (always allowed - no special permissions needed)
    ROUTE_GET("/tools/telemetry_status", HandleTelemetryStatus);
    ROUTE_POST("/tools/telemetry_config", HandleTelemetryConfig);

    #undef ROUTE_POST
    #undef ROUTE_POST_PERM
    #undef ROUTE_GET

    LOG_INFO("MCP server routes configured");
}

// ============================================================================
// Server Lifecycle
// ============================================================================

void MCPServer::ServerThread() {
    LOG_INFO("MCP server listening on {}:{}", config_.bind_address, config_.port);

    // Use configurable bind address (default: 127.0.0.1 for security)
    // Set to "0.0.0.0" in config to allow remote connections
    if (!http_server_->listen(config_.bind_address, config_.port)) {
        LOG_ERROR("Failed to start MCP server on {}:{}", config_.bind_address, config_.port);
        running_.store(false);
    }
}

bool MCPServer::Start(const MCPConfig& config) {
    if (running_.load()) {
        LOG_WARN("MCP server already running");
        return false;
    }

    config_ = config;

    if (!config_.enabled) {
        LOG_INFO("MCP server disabled in configuration");
        return false;
    }

    // Create HTTP server
    http_server_ = std::make_unique<httplib::Server>();

    // Allow immediate rebind even if previous instance left port in TIME_WAIT
    http_server_->set_socket_options([](socket_t sock) {
        int yes = 1;
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
    });

    SetupRoutes();

    running_.store(true);
    server_thread_ = std::thread(&MCPServer::ServerThread, this);

    LOG_INFO("MCP server started on port {} (auth: {})", config_.port, config_.require_auth ? "enabled" : "disabled");
    return true;
}

void MCPServer::Stop() {
    if (!running_.load()) {
        return;
    }

    running_.store(false);

    if (http_server_) {
        http_server_->stop();
    }

    if (server_thread_.joinable()) {
        server_thread_.join();
    }

    // Join DMA connect thread if still running
    if (dma_connect_thread_.joinable()) {
        dma_connect_thread_.join();
    }

    http_server_.reset();

    LOG_INFO("MCP server stopped");
}

} // namespace orpheus::mcp
