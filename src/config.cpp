// SPDX-License-Identifier: MIT
// Copyright 2026 Joel Rosdahl

#include "config.hpp"

#include "logger.hpp"

#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <string_view>

template<typename T> std::optional<T> parse_int(std::string_view str, int base = 10)
{
  T value{};
  auto [ptr, ec] = std::from_chars(str.data(), str.data() + str.size(), value, base);
  if (ec == std::errc{} && ptr == str.data() + str.size()) {
    return value;
  }
  return std::nullopt;
}

static std::optional<UrlLayout> parse_layout(const std::string& str)
{
  if (str == "bazel") {
    return UrlLayout::BAZEL;
  } else if (str == "flat") {
    return UrlLayout::FLAT;
  } else if (str == "subdirs") {
    return UrlLayout::SUBDIRS;
  } else {
    return std::nullopt;
  }
}

std::optional<Config> parse_config()
{
  Config config;

  const char* ipc_endpoint = std::getenv("CRSH_IPC_ENDPOINT");
  if (!ipc_endpoint || ipc_endpoint[0] == '\0') {
    LOG("CRSH_IPC_ENDPOINT not set");
    return std::nullopt;
  }
#ifdef _WIN32
  config.ipc_endpoint = std::string("\\\\.\\pipe\\") + ipc_endpoint;
#else
  config.ipc_endpoint = ipc_endpoint;
#endif
  LOG("IPC endpoint: " + config.ipc_endpoint);

  const char* url = std::getenv("CRSH_URL");
  if (!url || url[0] == '\0') {
    LOG("CRSH_URL not set");
    return std::nullopt;
  }
  config.url = url;
  LOG("URL: " + config.url);

  const char* idle_timeout = std::getenv("CRSH_IDLE_TIMEOUT");
  if (!idle_timeout || idle_timeout[0] == '\0') {
    idle_timeout = "0";
  }
  auto idle_val = parse_int<unsigned int>(idle_timeout);
  if (!idle_val) {
    LOG("CRSH_IDLE_TIMEOUT must be a non-negative integer");
    return std::nullopt;
  }
  config.idle_timeout_seconds = *idle_val;
  LOG("Idle timeout: " + std::to_string(config.idle_timeout_seconds));

  const char* ssl_cert_file = std::getenv("SSL_CERT_FILE");
  if (ssl_cert_file && ssl_cert_file[0] != '\0') {
    config.ssl_cert_file = ssl_cert_file;
  }

  const char* ssl_cert_dir = std::getenv("SSL_CERT_DIR");
  if (ssl_cert_dir && ssl_cert_dir[0] != '\0') {
    config.ssl_cert_dir = ssl_cert_dir;
  }

  const char* num_attr_str = std::getenv("CRSH_NUM_ATTR");
  if (!num_attr_str || num_attr_str[0] == '\0') {
    num_attr_str = "0";
  }
  auto num_attr_val = parse_int<size_t>(num_attr_str);
  if (!num_attr_val) {
    LOG("CRSH_NUM_ATTR must be a non-negative integer");
    return std::nullopt;
  }
  size_t num_attr = *num_attr_val;
  std::optional<std::string> bearer_token_env;

  for (size_t i = 0; i < num_attr; ++i) {
    std::string key_env = "CRSH_ATTR_KEY_" + std::to_string(i);
    std::string value_env = "CRSH_ATTR_VALUE_" + std::to_string(i);

    const char* key = std::getenv(key_env.c_str());
    if (!key) {
      LOG(key_env + " not set");
      return std::nullopt;
    }
    const char* value = std::getenv(value_env.c_str());
    if (!value) {
      LOG(value_env + " not set");
      return std::nullopt;
    }

    std::string key_str(key);
    std::string value_str(value);

    LOG("Attribute: " + key_str + "=" + value_str);

    if (key_str == "bearer-token") {
      if (value_str.empty()) {
        config.diagnostics.push_back("error: bearer-token cannot be empty");
      } else {
        config.bearer_token = value_str;
      }
    } else if (key_str == "bearer-token-env") {
      bearer_token_env = value_str;
    } else if (key_str == "bearer-token-file") {
      if (value_str.empty()) {
        config.diagnostics.push_back("error: bearer-token-file cannot be empty");
      } else {
        config.bearer_token_file = value_str;
      }
    } else if (key_str == "password-env" || key_str == "password-file") {
      if (key_str == "password-env") {
        config.password = value_str; // Resolve the variable after validating attributes.
      } else {
        config.password_file = value_str;
      }
    } else if (key_str == "connection-pool-size") {
      auto size = parse_int<long>(value_str);
      if (!size) {
        config.diagnostics.push_back("error: invalid connection pool size \"" + value_str
                                     + "\": must be an integer");
      } else if (*size <= 0) {
        config.diagnostics.push_back("error: invalid connection pool size \"" + value_str
                                     + "\": must be positive");
      } else {
        config.connection_pool_size = *size;
      }
    } else if (key_str == "header") {
      size_t eq_pos = value_str.find('=');
      if (eq_pos != std::string::npos) {
        std::string header_name = value_str.substr(0, eq_pos);
        std::string header_value = value_str.substr(eq_pos + 1);
        config.headers.emplace_back(header_name, header_value);
      } else {
        config.diagnostics.push_back("error: invalid header (no \"=\"): " + value_str);
      }
    } else if (key_str == "layout") {
      auto layout = parse_layout(value_str);
      if (layout) {
        config.layout = *layout;
      } else {
        config.diagnostics.push_back("error: unknown layout: " + value_str);
      }
    } else if (key_str == "use-netrc") {
      config.use_netrc = (value_str == "true");
    } else if (key_str == "netrc-file") {
      config.use_netrc = true;
      config.netrc_file = value_str;
    } else {
      config.diagnostics.push_back("warning: unknown attribute: " + key_str);
    }
  }

  auto password_error = [&](const std::string& message) {
    config.password.reset();
    config.password_file.reset();
    config.diagnostics.push_back("error: " + message);
  };
  if (config.password || config.password_file) {
    if (config.password && config.password_file) {
      password_error("password-env and password-file cannot be combined");
    } else if (config.password) {
      const auto name = *config.password;
      const char* value = name.empty() ? nullptr : std::getenv(name.c_str());
      if (!value) {
        password_error("password-env variable is unset or its name is empty");
      } else {
        config.password = value;
      }
    } else if (config.password_file->empty()) {
      password_error("password-file cannot be empty");
    } else {
      std::error_code ec;
      auto path = std::filesystem::absolute(*config.password_file, ec);
      if (ec) {
        password_error("failed to resolve password-file: " + ec.message());
      } else {
        config.password_file = path.string();
      }
    }
  }

  if (bearer_token_env) {
    config.bearer_token.reset();
    if (config.bearer_token_file) {
      config.bearer_token_file.reset();
      config.diagnostics.push_back(
        "error: bearer-token-env and bearer-token-file cannot be combined");
    } else {
      const char* value =
        bearer_token_env->empty() ? nullptr : std::getenv(bearer_token_env->c_str());
      if (!value || value[0] == '\0') {
        config.diagnostics.push_back(
          "error: bearer-token-env requires a variable name and a non-empty value");
      } else {
        config.bearer_token = value;
      }
    }
  }

  if (config.bearer_token && config.bearer_token_file) {
    config.diagnostics.push_back("warning: bearer-token-file overrides bearer-token");
  }

  if (config.bearer_token_file) {
    // The helper changes its working directory to the filesystem root after
    // configuration, so resolve a relative path to absolute here.
    std::error_code ec;
    auto abs_path = std::filesystem::absolute(*config.bearer_token_file, ec);
    if (ec) {
      config.diagnostics.push_back("error: failed to resolve bearer token file \""
                                   + *config.bearer_token_file + "\": " + ec.message());
    } else {
      config.bearer_token_file = abs_path.string();
    }
  }

  for (const auto& diag : config.diagnostics) {
    LOG(diag);
  }

  return config;
}
