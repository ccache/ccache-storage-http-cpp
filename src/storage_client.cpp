// SPDX-License-Identifier: MIT
// Copyright 2026 Joel Rosdahl

#include "storage_client.hpp"

#include "logger.hpp"
#include "version.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <sstream>
#include <thread>

namespace {

static std::optional<std::string> read_credential_file(const std::string& path,
                                                       const std::string& description)
{
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    LOG("Failed to open " + description + " file \"" + path + "\"");
    return std::nullopt;
  }

  std::string contents((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  if (file.bad()) {
    LOG("Failed to read " + description + " file \"" + path + "\"");
    return std::nullopt;
  }
  return contents;
}

static std::optional<std::string> read_bearer_token_file(const std::string& path)
{
  auto contents = read_credential_file(path, "bearer token");
  if (!contents) {
    return std::nullopt;
  }
  auto& token = *contents;

  auto not_space = [](unsigned char c) { return !std::isspace(c); };
  token.erase(token.begin(), std::find_if(token.begin(), token.end(), not_space));
  token.erase(std::find_if(token.rbegin(), token.rend(), not_space).base(), token.end());

  if (token.empty()) {
    LOG("Bearer token file \"" + path + "\" is empty after stripping whitespace");
    return std::nullopt;
  }
  return contents;
}

static std::optional<std::string> read_password_file(const std::string& path)
{
  auto contents = read_credential_file(path, "password");
  if (!contents) {
    return std::nullopt;
  }
  auto& password = *contents;
  if (password.find('\0') != std::string::npos) {
    LOG("Password file \"" + path + "\" contains a NUL byte");
    return std::nullopt;
  }
  if (!password.empty() && password.back() == '\n') {
    password.pop_back();
    if (!password.empty() && password.back() == '\r') {
      password.pop_back();
    }
  }
  return contents;
}

static void refresh_credential_file(const std::optional<std::string>& path,
                                    const std::string& description,
                                    std::optional<std::filesystem::file_time_type>& last_mtime,
                                    std::optional<std::string>& credential,
                                    std::optional<std::string> (*read_file)(const std::string&))
{
  if (!path) {
    return;
  }

  std::error_code ec;
  auto mtime = std::filesystem::last_write_time(*path, ec);
  if (ec) {
    last_mtime.reset();
    LOG("Failed to stat " + description + " file \"" + *path + "\": " + ec.message());
    return;
  }

  if (last_mtime && mtime == *last_mtime) {
    return;
  }
  last_mtime = mtime;

  auto contents = read_file(*path);
  if (contents) {
    credential = std::move(contents);
  }
}

static std::string build_url(const Config& config, const std::string& hex_key)
{
  std::string base_url = config.url;

  if (base_url.empty() || base_url.back() != '/') {
    base_url += '/';
  }

  std::ostringstream url;
  url << base_url;

  switch (config.layout) {
  case UrlLayout::BAZEL: {
    // Bazel format: ac/ + 64 hex digits, so pad shorter keys by repeating the key to reach the
    // expected SHA256 size.
    constexpr size_t sha256_hex_size = 64;
    std::string bazel_key;
    if (!hex_key.empty()) {
      while (bazel_key.size() < sha256_hex_size) {
        bazel_key.append(hex_key, 0, sha256_hex_size - bazel_key.size());
      }
    }
    url << "ac/" << bazel_key;
    break;
  }

  case UrlLayout::FLAT:
    url << hex_key;
    break;

  case UrlLayout::SUBDIRS:
    if (hex_key.size() >= 2) {
      url << hex_key.substr(0, 2) << "/" << hex_key.substr(2);
    } else {
      url << hex_key;
    }
    break;
  }

  return url.str();
}

} // namespace

StorageClient::StorageClient(uv_loop_t& loop, const Config& config)
  : _loop(loop),
    _config(config),
    _bearer_token(config.bearer_token),
    _password(config.password)
{
}

StorageClient::~StorageClient()
{
  shut_down();
  curl_global_cleanup();
}

void StorageClient::shut_down()
{
  if (_shut_down) {
    return;
  }
  _shut_down = true;

  if (_multi_handle) {
    for (auto& pair : _active_requests) {
      curl_multi_remove_handle(_multi_handle, pair.first);
      if (pair.second->headers) {
        curl_slist_free_all(pair.second->headers);
      }
      curl_easy_cleanup(pair.first);
    }
    _active_requests.clear();
    curl_multi_cleanup(_multi_handle);
    _multi_handle = nullptr;
  }

  if (_timeout_timer.data) {
    uv_timer_stop(&_timeout_timer);
    uv_close(reinterpret_cast<uv_handle_t*>(&_timeout_timer), nullptr);
    _timeout_timer.data = nullptr;
  }
}

bool StorageClient::init()
{
  CURLcode result = curl_global_init(CURL_GLOBAL_DEFAULT);
  if (result != CURLE_OK) {
    LOG("Failed to initialize curl: " + std::string(curl_easy_strerror(result)));
    return false;
  }

  _multi_handle = curl_multi_init();
  if (!_multi_handle) {
    LOG("Failed to initialize curl multi handle");
    return false;
  }

  long connection_pool_size =
    _config.connection_pool_size.value_or(std::max<long>(32, std::thread::hardware_concurrency()));
  curl_multi_setopt(_multi_handle, CURLMOPT_SOCKETFUNCTION, socket_callback);
  curl_multi_setopt(_multi_handle, CURLMOPT_SOCKETDATA, this);
  curl_multi_setopt(_multi_handle, CURLMOPT_TIMERFUNCTION, timer_callback);
  curl_multi_setopt(_multi_handle, CURLMOPT_TIMERDATA, this);
  curl_multi_setopt(_multi_handle, CURLMOPT_MAX_HOST_CONNECTIONS, connection_pool_size);
  curl_multi_setopt(_multi_handle, CURLMOPT_MAXCONNECTS, connection_pool_size);

  int uv_result = uv_timer_init(&_loop, &_timeout_timer);
  if (uv_result != 0) {
    LOG("Failed to initialize curl timeout timer: " + std::string(uv_strerror(uv_result)));
    curl_multi_cleanup(_multi_handle);
    _multi_handle = nullptr;
    return false;
  }
  _timeout_timer.data = this;

  return true;
}

void StorageClient::exists(const std::string& hex_key, StorageCallback&& callback)
{
  auto request = std::make_unique<HttpRequest>();
  request->operation = HttpOperation::HEAD;
  request->url = build_url(_config, hex_key);
  request->callback = std::move(callback);

  LOG("HEAD " + request->url);

  CURL* handle = create_easy_handle(request.get());
  if (!handle) {
    request->callback(StorageResponse{StorageResult::ERROR, "Failed to create curl handle", {}});
    return;
  }

  curl_easy_setopt(handle, CURLOPT_NOBODY, 1L);
  _active_requests[handle] = std::move(request);
  curl_multi_add_handle(_multi_handle, handle);
}

void StorageClient::get(const std::string& hex_key, StorageCallback&& callback)
{
  auto request = std::make_unique<HttpRequest>();
  request->operation = HttpOperation::GET;
  request->url = build_url(_config, hex_key);
  request->callback = std::move(callback);

  LOG("GET " + request->url);

  CURL* handle = create_easy_handle(request.get());
  if (!handle) {
    request->callback(StorageResponse{StorageResult::ERROR, "Failed to create curl handle", {}});
    return;
  }

  curl_easy_setopt(handle, CURLOPT_HTTPGET, 1L);
  _active_requests[handle] = std::move(request);
  curl_multi_add_handle(_multi_handle, handle);
}

void StorageClient::put(const std::string& hex_key,
                        DataSlice&& data,
                        bool overwrite,
                        StorageCallback&& callback)
{
  LOG("PUT " + hex_key + " (" + std::to_string(data.size)
      + " bytes, overwrite=" + (overwrite ? "true" : "false") + ")");

  if (overwrite) {
    do_put(hex_key, std::move(data), std::move(callback));
  } else {
    std::string url = build_url(_config, hex_key);
    auto request = std::make_unique<HttpRequest>();
    request->operation = HttpOperation::HEAD;
    request->url = url;

    CURL* handle = create_easy_handle(request.get());
    if (!handle) {
      callback(StorageResponse{StorageResult::ERROR, "Failed to create curl handle", {}});
      return;
    }

    request->callback = [this, hex_key, data = std::move(data), callback = std::move(callback)](
                          StorageResponse&& response) mutable {
      if (response.result == StorageResult::NOOP) {
        LOG("HEAD check: resource doesn't exist, proceeding with PUT");
        do_put(hex_key, std::move(data), std::move(callback));
      } else if (response.result == StorageResult::OK) {
        LOG("HEAD check: resource exists, not overwriting");
        callback(StorageResponse{StorageResult::NOOP, "", {}});
      } else {
        callback(std::move(response));
      }
    };

    curl_easy_setopt(handle, CURLOPT_NOBODY, 1L);
    _active_requests[handle] = std::move(request);
    curl_multi_add_handle(_multi_handle, handle);
  }
}

void StorageClient::do_put(const std::string& hex_key, DataSlice&& data, StorageCallback&& callback)
{
  auto request = std::make_unique<HttpRequest>();
  request->operation = HttpOperation::PUT;
  request->url = build_url(_config, hex_key);
  request->request_data = std::move(data);
  request->callback = std::move(callback);

  CURL* handle = create_easy_handle(request.get());
  if (!handle) {
    request->callback(StorageResponse{StorageResult::ERROR, "Failed to create curl handle", {}});
    return;
  }

  auto filesize = static_cast<curl_off_t>(request->request_data.size);
  curl_easy_setopt(handle, CURLOPT_UPLOAD, 1L);
  curl_easy_setopt(handle, CURLOPT_INFILESIZE_LARGE, filesize);
  curl_easy_setopt(handle, CURLOPT_READFUNCTION, read_callback);
  curl_easy_setopt(handle, CURLOPT_READDATA, request.get());
  curl_easy_setopt(handle, CURLOPT_SEEKFUNCTION, seek_callback);
  curl_easy_setopt(handle, CURLOPT_SEEKDATA, request.get());
  _active_requests[handle] = std::move(request);
  curl_multi_add_handle(_multi_handle, handle);
}

void StorageClient::remove(const std::string& hex_key, StorageCallback&& callback)
{
  auto request = std::make_unique<HttpRequest>();
  request->operation = HttpOperation::DELETE;
  request->url = build_url(_config, hex_key);
  request->callback = std::move(callback);

  LOG("DELETE " + request->url);

  CURL* handle = create_easy_handle(request.get());
  if (!handle) {
    request->callback(StorageResponse{StorageResult::ERROR, "Failed to create curl handle", {}});
    return;
  }

  curl_easy_setopt(handle, CURLOPT_CUSTOMREQUEST, "DELETE");
  _active_requests[handle] = std::move(request);
  curl_multi_add_handle(_multi_handle, handle);
}

CURL* StorageClient::create_easy_handle(HttpRequest* request)
{
  CURL* handle = curl_easy_init();
  if (!handle) {
    return nullptr;
  }

  refresh_password();
  refresh_bearer_token();

  request->easy_handle = handle;

  curl_easy_setopt(handle, CURLOPT_ERRORBUFFER, request->error_buf);
  curl_easy_setopt(handle, CURLOPT_EXPECT_100_TIMEOUT_MS, 0L);
  curl_easy_setopt(handle, CURLOPT_USERAGENT, "ccache-storage-http-cpp/" PROJECT_VERSION);
  curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(handle, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
  curl_easy_setopt(handle, CURLOPT_MAXREDIRS, 5L);
  curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(handle, CURLOPT_PRIVATE, request);
  curl_easy_setopt(handle, CURLOPT_TCP_KEEPALIVE, 1L);
  curl_easy_setopt(handle, CURLOPT_URL, request->url.c_str());
  curl_easy_setopt(handle, CURLOPT_WRITEDATA, request);
  curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, write_callback);

  if (_config.ssl_cert_file) {
    curl_easy_setopt(handle, CURLOPT_CAINFO, _config.ssl_cert_file->c_str());
  }

  if (_config.ssl_cert_dir) {
    curl_easy_setopt(handle, CURLOPT_CAPATH, _config.ssl_cert_dir->c_str());
  }

  if (_password) {
    curl_easy_setopt(handle, CURLOPT_PASSWORD, _password->c_str());
  }

  if (_config.use_netrc) {
    curl_easy_setopt(handle, CURLOPT_NETRC, CURL_NETRC_OPTIONAL);
    if (_config.netrc_file) {
      curl_easy_setopt(handle, CURLOPT_NETRC_FILE, _config.netrc_file->c_str());
    }
  }

  curl_slist* headers = nullptr;

  if (_bearer_token) {
    std::string auth_header = "Authorization: Bearer " + *_bearer_token;
    headers = curl_slist_append(headers, auth_header.c_str());
  }

  for (const auto& header : _config.headers) {
    std::string header_line = header.first + ": " + header.second;
    headers = curl_slist_append(headers, header_line.c_str());
  }

  if (headers) {
    curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers);
    request->headers = headers;
  }

  return handle;
}

void StorageClient::refresh_bearer_token()
{
  refresh_credential_file(_config.bearer_token_file,
                          "bearer token",
                          _bearer_token_file_mtime,
                          _bearer_token,
                          read_bearer_token_file);
}

void StorageClient::refresh_password()
{
  refresh_credential_file(
    _config.password_file, "password", _password_file_mtime, _password, read_password_file);
}

CurlSocketContext* StorageClient::create_socket_context(curl_socket_t sockfd)
{
  auto ctx = new CurlSocketContext;
  ctx->sockfd = sockfd;
  ctx->client = this;
  uv_poll_init_socket(&_loop, &ctx->poll_handle, sockfd);
  ctx->poll_handle.data = ctx;
  return ctx;
}

void StorageClient::destroy_socket_context(CurlSocketContext* ctx)
{
  uv_poll_stop(&ctx->poll_handle);
  uv_close(reinterpret_cast<uv_handle_t*>(&ctx->poll_handle),
           [](uv_handle_t* handle) { delete static_cast<CurlSocketContext*>(handle->data); });
}

void StorageClient::check_multi_info()
{
  CURLMsg* msg;
  int msgs_left;

  while ((msg = curl_multi_info_read(_multi_handle, &msgs_left))) {
    if (msg->msg != CURLMSG_DONE) {
      continue;
    }

    CURL* handle = msg->easy_handle;
    CURLcode result = msg->data.result;
    HttpRequest* request = nullptr;
    curl_easy_getinfo(handle, CURLINFO_PRIVATE, &request);

    long http_code = 0;
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &http_code);

    StorageResult http_result = StorageResult::ERROR;
    std::string error;

    if (result != CURLE_OK) {
      error = request->error_buf[0] ? request->error_buf : curl_easy_strerror(result);
      LOG("Curl error: " + error);
      http_result = StorageResult::ERROR;
    } else {
      switch (request->operation) {
      case HttpOperation::GET:
        if (http_code == 200) {
          http_result = StorageResult::OK;
        } else if (http_code == 404) {
          // Not found means key doesn't exist -> NOOP
          http_result = StorageResult::NOOP;
          request->response_data.clear();
        } else {
          error = "HTTP " + std::to_string(http_code);
          http_result = StorageResult::ERROR;
        }
        break;

      case HttpOperation::HEAD:
        // HEAD is used to check if resource exists before PUT.
        if (http_code == 200) {
          // Resource exists -> OK (callback will convert to NOOP if needed)
          http_result = StorageResult::OK;
        } else if (http_code == 404) {
          // Resource doesn't exist -> NOOP (callback will proceed with PUT)
          http_result = StorageResult::NOOP;
        } else {
          // Other HTTP error from HEAD
          error = "HTTP " + std::to_string(http_code);
          http_result = StorageResult::ERROR;
        }
        break;

      case HttpOperation::PUT:
        if (http_code >= 200 && http_code < 300) {
          http_result = StorageResult::OK;
        } else if (http_code == 412 || http_code == 409) {
          // Precondition failed or conflict -> NOOP (key already exists, not overwritten)
          http_result = StorageResult::NOOP;
        } else {
          error = "HTTP " + std::to_string(http_code);
          http_result = StorageResult::ERROR;
        }
        break;

      case HttpOperation::DELETE:
        if (http_code >= 200 && http_code < 300) {
          http_result = StorageResult::OK;
        } else if (http_code == 404) {
          // Key not found -> NOOP (nothing to remove)
          http_result = StorageResult::NOOP;
        } else {
          error = "HTTP " + std::to_string(http_code);
          http_result = StorageResult::ERROR;
        }
        break;
      }
    }

    LOG("Request completed: " + request->url + " HTTP " + std::to_string(http_code));

    auto it = _active_requests.find(handle);
    if (it != _active_requests.end()) {
      auto req = std::move(it->second);
      _active_requests.erase(it);
      curl_multi_remove_handle(_multi_handle, handle);
      if (req->headers) {
        curl_slist_free_all(req->headers);
      }
      curl_easy_cleanup(handle);
      req->callback(StorageResponse{http_result, std::move(error), std::move(req->response_data)});
    }
  }
}

int StorageClient::socket_callback(
  CURL* /*handle*/, curl_socket_t s, int what, void* userp, void* socketp)
{
  StorageClient* client = static_cast<StorageClient*>(userp);
  CurlSocketContext* ctx = static_cast<CurlSocketContext*>(socketp);

  if (what == CURL_POLL_REMOVE) {
    if (ctx) {
      client->destroy_socket_context(ctx);
    }
    return 0;
  }

  if (!ctx) {
    ctx = client->create_socket_context(s);
    curl_multi_assign(client->_multi_handle, s, ctx);
  }

  int events = 0;
  if (what & CURL_POLL_IN) {
    events |= UV_READABLE;
  }
  if (what & CURL_POLL_OUT) {
    events |= UV_WRITABLE;
  }

  uv_poll_start(&ctx->poll_handle, events, on_poll);

  return 0;
}

int StorageClient::timer_callback(CURLM* /*handle*/, long timeout_ms, void* userp)
{
  StorageClient* client = static_cast<StorageClient*>(userp);

  if (timeout_ms < 0) {
    uv_timer_stop(&client->_timeout_timer);
  } else {
    uv_timer_start(&client->_timeout_timer, on_timeout, timeout_ms, 0);
  }

  return 0;
}

void StorageClient::on_timeout(uv_timer_t* handle)
{
  StorageClient* client = static_cast<StorageClient*>(handle->data);
  int running_handles;
  curl_multi_socket_action(client->_multi_handle, CURL_SOCKET_TIMEOUT, 0, &running_handles);
  client->check_multi_info();
}

void StorageClient::on_poll(uv_poll_t* handle, int status, int events)
{
  CurlSocketContext* ctx = static_cast<CurlSocketContext*>(handle->data);
  StorageClient* client = ctx->client;

  int flags = 0;
  if (status < 0) {
    flags = CURL_CSELECT_ERR;
  } else {
    if (events & UV_READABLE) {
      flags |= CURL_CSELECT_IN;
    }
    if (events & UV_WRITABLE) {
      flags |= CURL_CSELECT_OUT;
    }
  }

  int running_handles;
  curl_multi_socket_action(client->_multi_handle, ctx->sockfd, flags, &running_handles);
  client->check_multi_info();
}

size_t StorageClient::write_callback(char* ptr, size_t size, size_t nmemb, void* userdata)
{
  HttpRequest* request = static_cast<HttpRequest*>(userdata);

  if (request->response_data.capacity() == 0 && request->operation == HttpOperation::GET) {
    curl_off_t content_length = -1;
    CURLcode result =
      curl_easy_getinfo(request->easy_handle, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &content_length);
    if (result == CURLE_OK && content_length > 0
        && static_cast<uint64_t>(content_length) <= std::numeric_limits<size_t>::max()) {
      request->response_data.reserve(static_cast<size_t>(content_length));
    }
  }

  size_t total = size * nmemb;
  request->response_data.insert(request->response_data.end(), ptr, ptr + total);
  return total;
}

size_t StorageClient::read_callback(char* ptr, size_t size, size_t nmemb, void* userdata)
{
  HttpRequest* request = static_cast<HttpRequest*>(userdata);

  size_t max_bytes = size * nmemb;
  size_t data_offset = request->request_data.offset;
  const auto data = request->request_data.storage.data() + data_offset;
  size_t data_size = request->request_data.size;
  size_t remaining = (request->upload_pos < data_size) ? (data_size - request->upload_pos) : 0;
  size_t to_copy = std::min(remaining, max_bytes);
  if (to_copy > 0) {
    std::memcpy(ptr, data + request->upload_pos, to_copy);
    request->upload_pos += to_copy;
  }

  return to_copy;
}

int StorageClient::seek_callback(void* userdata, curl_off_t offset, int origin)
{
  auto* request = static_cast<HttpRequest*>(userdata);

  auto seek_from = [request, offset](uintmax_t base) {
    uintmax_t position;
    if (offset < 0) {
      uintmax_t backward = static_cast<uintmax_t>(-(offset + 1)) + 1;
      if (backward > base) {
        return CURL_SEEKFUNC_FAIL;
      }
      position = base - backward;
    } else {
      uintmax_t forward = static_cast<uintmax_t>(offset);
      if (forward > request->request_data.size - base) {
        return CURL_SEEKFUNC_FAIL;
      }
      position = base + forward;
    }

    request->upload_pos = static_cast<size_t>(position);
    return CURL_SEEKFUNC_OK;
  };

  switch (origin) {
  case SEEK_SET:
    return seek_from(0);
  case SEEK_CUR:
    return seek_from(request->upload_pos);
  case SEEK_END:
    return seek_from(request->request_data.size);
  default:
    return CURL_SEEKFUNC_FAIL;
  }
}
