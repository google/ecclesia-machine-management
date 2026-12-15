/*
 * Copyright 2020 Google LLC
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "ecclesia/lib/http/curl_client.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "curl/curl.h"
#include "curl/system.h"
#include "ecclesia/lib/file/test_filesystem.h"
#include "ecclesia/lib/http/client.h"
#include "ecclesia/lib/http/cred.pb.h"
#include "ecclesia/lib/redfish/testing/fake_redfish_server.h"
#include "single_include/nlohmann/json.hpp"
#include "tensorflow_serving/util/net_http/public/response_code_enum.h"
#include "tensorflow_serving/util/net_http/server/public/server_request_interface.h"

namespace ecclesia {
namespace {

using testing::Eq;
using testing::Field;
using testing::Gt;
using testing::IsEmpty;
using testing::Not;
using testing::Optional;
using testing::Return;
using testing::VariantWith;

// Records the options passed to curl_easy_setopt and skips the transfer, so
// tests can check the options CurlHttpClient sets without any network I/O.
class RecordingLibCurl : public LibCurlProxy {
 public:
  using Value = std::variant<bool, uint32_t, uint64_t, curl_off_t, std::string>;

  using LibCurlProxy::curl_easy_setopt;
  CURLcode curl_easy_setopt(CURL* curl, CURLoption option,
                            bool param) override {
    return Record(curl, option, param);
  }
  CURLcode curl_easy_setopt(CURL* curl, CURLoption option,
                            uint32_t param) override {
    return Record(curl, option, param);
  }
  CURLcode curl_easy_setopt(CURL* curl, CURLoption option,
                            uint64_t param) override {
    return Record(curl, option, param);
  }
  CURLcode curl_easy_setopt(CURL* curl, CURLoption option,
                            curl_off_t param) override {
    return Record(curl, option, param);
  }
  CURLcode curl_easy_setopt(CURL* curl, CURLoption option,
                            const std::string& param) override {
    return Record(curl, option, param);
  }

  CURLcode curl_easy_perform(CURL* curl) override {
    return CURLE_COULDNT_CONNECT;
  }

  // Returns the last value set for `option`, if any.
  std::optional<Value> LastValue(CURLoption option) const {
    std::optional<Value> last;
    for (const auto& [recorded_option, value] : calls_) {
      if (recorded_option == option) {
        last = value;
      }
    }
    return last;
  }

 private:
  template <typename T>
  CURLcode Record(CURL* curl, CURLoption option, const T& param) {
    calls_.emplace_back(option, param);
    return LibCurlProxy::curl_easy_setopt(curl, option, param);
  }

  std::vector<std::pair<CURLoption, Value>> calls_;
};

HttpCredential GetSimpleCredential() {
  auto cred = HttpCredential();
  cred.set_username("user");
  cred.set_password("password");
  return cred;
}

class CurlHttpClientTest : public ::testing::Test {
 protected:
  CurlHttpClientTest()
      : server_("barebones_session_auth/mockup.shar"),
        endpoint_(absl::StrFormat("%s:%d", server_.GetConfig().hostname,
                                  server_.GetConfig().port)),
        curl_http_client_(LibCurlProxy::CreateInstance(), HttpCredential()) {}

  FakeRedfishServer server_;
  const std::string endpoint_;
  CurlHttpClient curl_http_client_;
};

TEST_F(CurlHttpClientTest, CanGet) {
  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1", endpoint_);
  auto result = curl_http_client_.Get(std::move(req));
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(200));
  nlohmann::json expected =
      nlohmann::json::parse(R"json({
  "@odata.context": "/redfish/v1/$metadata#ServiceRoot.ServiceRoot",
  "@odata.id": "/redfish/v1",
  "@odata.type": "#ServiceRoot.v1_5_0.ServiceRoot",
  "Chassis": {
      "@odata.id": "/redfish/v1/Chassis"
  },
  "EventService": {
      "@odata.id": "/redfish/v1/EventService"
  },
  "Id": "RootService",
  "Links": {
      "Sessions": {
          "@odata.id": "/redfish/v1/SessionService/Sessions"
      }
  },
  "Name": "Root Service",
  "RedfishVersion": "1.6.1"
})json",
                            nullptr, /*allow_exceptions=*/false);
  EXPECT_THAT(result->GetBodyJson(), Eq(expected));
}

TEST_F(CurlHttpClientTest, GetInvalidJson) {
  bool called = false;
  server_.AddHttpGetHandler(
      "/redfish/v1",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        called = true;
        // Construct the success message.
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        // Return some invalid JSON.
        req->WriteResponseString("{");
        req->Reply();
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1", endpoint_);
  auto result = curl_http_client_.Get(std::move(req));
  ASSERT_TRUE(called);
  EXPECT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(200));
  EXPECT_TRUE(result->GetBodyJson().is_discarded());
}

TEST_F(CurlHttpClientTest, GetError) {
  auto result_json = nlohmann::json::parse(R"json({
  "error": {
    "code": "Base.1.0.GeneralError",
    "message": "A general error has occurred.  See Resolution for information on how to resolve the error, or @Message.ExtendedInfo if Resolution is not provided."
  }
})json");

  bool called = false;
  server_.AddHttpGetHandler(
      "/redfish/v1",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        called = true;
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString(result_json.dump());
        req->ReplyWithStatus(
            ::tensorflow::serving::net_http::HTTPStatusCode::ERROR);
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1", endpoint_);
  auto result = curl_http_client_.Get(std::move(req));
  ASSERT_TRUE(called);
  EXPECT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(500));
  EXPECT_THAT(result->GetBodyJson(), Eq(result_json));
}

TEST_F(CurlHttpClientTest, CanPost) {
  auto request_json = nlohmann::json::parse(R"json({
  "ResetType": "PowerCycle"
})json");
  auto result_json = nlohmann::json::parse(R"json({
  "error": {
    "code": "Base.1.0.Success",
    "message": "Successfully Completed Request",
    "@Message.ExtendedInfo": [
      {
      "@odata.type": "#Message.v1_0_0.Message",
      "MessageId": "Base.1.0.Success",
      "Message": "Successfully Completed Request",
      "Severity": "OK",
      "Resolution": "None"
      }
    ]
  }
})json");

  bool called = false;
  server_.AddHttpPostHandler(
      "/redfish/v1/Chassis/1/Actions/Chassis.Reset",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        int64_t size;
        auto buf = req->ReadRequestBytes(&size);
        ASSERT_THAT(size, Gt(0));
        auto read_request = nlohmann::json::parse(
            absl::string_view(buf.get(), size), /*cb=*/nullptr,
            /*allow_exceptions=*/false);
        ASSERT_FALSE(read_request.is_discarded());
        EXPECT_THAT(read_request, Eq(request_json));
        called = true;
        // Construct the success message.
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString(result_json.dump());
        req->Reply();
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/Chassis/1/Actions/Chassis.Reset",
                             endpoint_);
  req->body = request_json.dump();
  auto result = curl_http_client_.Post(std::move(req));
  ASSERT_TRUE(called);
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(200));
  EXPECT_THAT(result->GetBodyJson(), Eq(result_json));
}

TEST_F(CurlHttpClientTest, PostInvalidJson) {
  auto request_json = nlohmann::json::parse(R"json({
  "ResetType": "PowerCycle"
})json");
  bool called = false;
  server_.AddHttpPostHandler(
      "/redfish/v1/Chassis/1/Actions/Chassis.Reset",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        called = true;
        // Construct the success message.
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        // Return some invalid JSON.
        req->WriteResponseString("{");
        req->Reply();
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/Chassis/1/Actions/Chassis.Reset",
                             endpoint_);
  req->body = request_json.dump();
  auto result = curl_http_client_.Post(std::move(req));
  ASSERT_TRUE(called);
  EXPECT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(200));
  EXPECT_TRUE(result->GetBodyJson().is_discarded());
}

TEST_F(CurlHttpClientTest, PostError) {
  auto request_json = nlohmann::json::parse(R"json({
  "ResetType": "PowerCycle"
})json");
  auto result_json = nlohmann::json::parse(R"json({
  "error": {
    "code": "Base.1.0.GeneralError",
    "message": "A general error has occurred.  See Resolution for information on how to resolve the error, or @Message.ExtendedInfo if Resolution is not provided."
  }
})json");

  bool called = false;
  server_.AddHttpPostHandler(
      "/redfish/v1/Chassis/1/Actions/Chassis.Reset",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        called = true;
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString(result_json.dump());
        req->ReplyWithStatus(
            ::tensorflow::serving::net_http::HTTPStatusCode::ERROR);
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/Chassis/1/Actions/Chassis.Reset",
                             endpoint_);
  req->body = request_json.dump();
  auto result = curl_http_client_.Post(std::move(req));
  ASSERT_TRUE(called);
  EXPECT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(500));
  EXPECT_THAT(result->GetBodyJson(), Eq(result_json));
}

TEST_F(CurlHttpClientTest, CanPatch) {
  auto request_json = nlohmann::json::parse(R"json({
  "Name": "TestName"
})json");
  auto result_json = nlohmann::json::parse(R"json({
    "@odata.context": "/redfish/v1/$metadata#Chassis.Chassis",
    "@odata.id": "/redfish/v1/Chassis/1",
    "@odata.type": "#Chassis.v1_10_0.Chassis",
    "Id": "chassis",
    "Name": "TestName",
    "Status": {
        "State": "StandbyOffline"
    }
})json");

  bool called = false;
  server_.AddHttpPatchHandler(
      "/redfish/v1/Chassis/1",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        int64_t size;
        auto buf = req->ReadRequestBytes(&size);
        ASSERT_THAT(size, Gt(0));
        auto read_request = nlohmann::json::parse(
            absl::string_view(buf.get(), size), /*cb=*/nullptr,
            /*allow_exceptions=*/false);
        ASSERT_FALSE(read_request.is_discarded());
        EXPECT_THAT(read_request, Eq(request_json));
        called = true;
        // Construct the success message.
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString(result_json.dump());
        req->Reply();
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/Chassis/1", endpoint_);
  req->body = request_json.dump();
  auto result = curl_http_client_.Patch(std::move(req));
  ASSERT_TRUE(called);
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(200));
  EXPECT_THAT(result->GetBodyJson(), Eq(result_json));
}

TEST_F(CurlHttpClientTest, PatchInvalidJson) {
  auto request_json = nlohmann::json::parse(R"json({
  "Name": "TestName"
})json");
  bool called = false;
  server_.AddHttpPatchHandler(
      "/redfish/v1/Chassis/1",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        called = true;
        // Construct the success message.
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        // Return some invalid JSON.
        req->WriteResponseString("{");
        req->Reply();
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/Chassis/1", endpoint_);
  req->body = request_json.dump();
  auto result = curl_http_client_.Patch(std::move(req));
  ASSERT_TRUE(called);
  EXPECT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(200));
  EXPECT_TRUE(result->GetBodyJson().is_discarded());
}

TEST_F(CurlHttpClientTest, PatchError) {
  auto request_json = nlohmann::json::parse(R"json({
  "Name": "TestName"
})json");
  auto result_json = nlohmann::json::parse(R"json({
  "error": {
    "code": "Base.1.0.GeneralError",
    "message": "A general error has occurred.  See Resolution for information on how to resolve the error, or @Message.ExtendedInfo if Resolution is not provided."
  }
})json");

  bool called = false;
  server_.AddHttpPatchHandler(
      "/redfish/v1/Chassis/1",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        called = true;
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString(result_json.dump());
        req->ReplyWithStatus(
            ::tensorflow::serving::net_http::HTTPStatusCode::ERROR);
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/Chassis/1", endpoint_);
  req->body = request_json.dump();
  auto result = curl_http_client_.Patch(std::move(req));
  ASSERT_TRUE(called);
  EXPECT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(500));
  EXPECT_THAT(result->GetBodyJson(), Eq(result_json));
}

TEST_F(CurlHttpClientTest, CanDelete) {
  auto result_json = nlohmann::json::parse(R"json({
    "@odata.context": "/redfish/v1/$metadata#Chassis.Chassis",
    "@odata.id": "/redfish/v1/Chassis/1",
    "@odata.type": "#Chassis.v1_10_0.Chassis",
    "Id": "chassis",
    "Name": "Name",
    "Status": {
        "State": "StandbyOffline"
    }
})json");

  bool called = false;
  server_.AddHttpDeleteHandler(
      "/redfish/v1/Chassis/1",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        called = true;
        // Construct the success message.
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString(result_json.dump());
        req->Reply();
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/Chassis/1", endpoint_);
  auto result = curl_http_client_.Delete(std::move(req));
  ASSERT_TRUE(called);
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(200));
  EXPECT_THAT(result->GetBodyJson(), Eq(result_json));
}

TEST_F(CurlHttpClientTest, DeleteError) {
  auto result_json = nlohmann::json::parse(R"json({
  "error": {
    "code": "Base.1.0.GeneralError",
    "message": "A general error has occurred.  See Resolution for information on how to resolve the error, or @Message.ExtendedInfo if Resolution is not provided."
  }
})json");

  bool called = false;
  server_.AddHttpDeleteHandler(
      "/redfish/v1/Chassis/1",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        called = true;
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString(result_json.dump());
        req->ReplyWithStatus(
            ::tensorflow::serving::net_http::HTTPStatusCode::ERROR);
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/Chassis/1", endpoint_);
  auto result = curl_http_client_.Delete(std::move(req));
  ASSERT_TRUE(called);
  EXPECT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(500));
  EXPECT_THAT(result->GetBodyJson(), Eq(result_json));
}

TEST_F(CurlHttpClientTest, CanPut) {
  auto result_json = nlohmann::json::parse(R"json({
    "@odata.context": "/redfish/v1/$metadata#Chassis.Chassis",
    "@odata.id": "/redfish/v1/Chassis/1",
    "@odata.type": "#Chassis.v1_10_0.Chassis",
    "Id": "chassis",
    "Name": "Name",
    "Status": {
        "State": "StandbyOffline"
    }
})json");

  bool called = false;
  server_.AddHttpPutHandler(
      "/redfish/v1/Chassis/1",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        called = true;
        // Construct the success message.
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString(result_json.dump());
        req->Reply();
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/Chassis/1", endpoint_);
  auto result = curl_http_client_.Put(std::move(req));
  ASSERT_TRUE(called);
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(200));
  EXPECT_THAT(result->GetBodyJson(), Eq(result_json));
}

TEST_F(CurlHttpClientTest, PutError) {
  auto result_json = nlohmann::json::parse(R"json({
  "error": {
    "code": "Base.1.0.GeneralError",
    "message": "A general error has occurred.  See Resolution for information on how to resolve the error, or @Message.ExtendedInfo if Resolution is not provided."
  }
})json");

  bool called = false;
  server_.AddHttpPutHandler(
      "/redfish/v1/Chassis/1",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        called = true;
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString(result_json.dump());
        req->ReplyWithStatus(
            ::tensorflow::serving::net_http::HTTPStatusCode::ERROR);
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/Chassis/1", endpoint_);
  auto result = curl_http_client_.Put(std::move(req));
  ASSERT_TRUE(called);
  EXPECT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(500));
  EXPECT_THAT(result->GetBodyJson(), Eq(result_json));
}

class MockIncrementalResponseHandler
    : public HttpClient::IncrementalResponseHandler {
 public:
  MOCK_METHOD(absl::Status, OnResponseHeaders,
              (const HttpClient::HttpResponse&), (override));
  MOCK_METHOD(absl::Status, OnBodyData, (absl::string_view), (override));
  MOCK_METHOD(bool, IsCancelled, (), (const, override));
};

TEST_F(CurlHttpClientTest, CanGetIncremental) {
  nlohmann::json expected =
      nlohmann::json::parse(R"json({
  "@odata.context": "/redfish/v1/$metadata#ServiceRoot.ServiceRoot",
  "@odata.id": "/redfish/v1",
  "@odata.type": "#ServiceRoot.v1_5_0.ServiceRoot",
  "Chassis": {
      "@odata.id": "/redfish/v1/Chassis"
  },
  "EventService": {
      "@odata.id": "/redfish/v1/EventService"
  },
  "Id": "RootService",
  "Links": {
      "Sessions": {
          "@odata.id": "/redfish/v1/SessionService/Sessions"
      }
  },
  "Name": "Root Service",
  "RedfishVersion": "1.6.1"
})json",
                            nullptr, /*allow_exceptions=*/false);

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1", endpoint_);
  std::string body;
  MockIncrementalResponseHandler mock_handler;
  EXPECT_CALL(mock_handler, IsCancelled()).WillRepeatedly(Return(false));

  testing::InSequence seq;
  EXPECT_CALL(mock_handler,
              OnResponseHeaders(Field(&HttpClient::HttpResponse::code, 200)))
      .WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(mock_handler, OnBodyData(Not(IsEmpty())))
      .WillRepeatedly([&body](absl::string_view part) {
        body.append(part);
        return absl::OkStatus();
      });

  auto result = curl_http_client_.GetIncremental(std::move(req), &mock_handler);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(nlohmann::json::parse(body, /*cb=*/nullptr, false), expected);
}

TEST_F(CurlHttpClientTest, GetIncrementalError) {
  MockIncrementalResponseHandler mock_handler;
  EXPECT_CALL(mock_handler, IsCancelled()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_handler,
              OnResponseHeaders(Field(&HttpClient::HttpResponse::code, 200)))
      .WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(mock_handler, OnBodyData(Not(IsEmpty())))
      .WillOnce(Return(absl::InternalError("test error")));
  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/Chassis", endpoint_);
  auto result = curl_http_client_.GetIncremental(std::move(req), &mock_handler);
  EXPECT_EQ(result.code(), absl::StatusCode::kInternal);
  EXPECT_EQ(result.message(), "test error");
}

TEST_F(CurlHttpClientTest, GetIncrementalCancelled) {
  MockIncrementalResponseHandler mock_handler;
  EXPECT_CALL(mock_handler, OnResponseHeaders).Times(0);
  EXPECT_CALL(mock_handler, OnBodyData).Times(0);
  EXPECT_CALL(mock_handler, IsCancelled()).WillRepeatedly(Return(true));
  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/Chassis", endpoint_);
  auto result = curl_http_client_.GetIncremental(std::move(req), &mock_handler);
  EXPECT_EQ(result.code(), absl::StatusCode::kCancelled);
}

TEST_F(CurlHttpClientTest, CanPostIncremental) {
  auto request_json = nlohmann::json::parse(R"json({
  "ResetType": "PowerCycle"
})json");
  auto result_json = nlohmann::json::parse(R"json({
  "error": {
    "code": "Base.1.0.Success",
    "message": "Successfully Completed Request",
    "@Message.ExtendedInfo": [
      {
      "@odata.type": "#Message.v1_0_0.Message",
      "MessageId": "Base.1.0.Success",
      "Message": "Successfully Completed Request",
      "Severity": "OK",
      "Resolution": "None"
      }
    ]
  }
})json");

  bool called = false;
  server_.AddHttpPostHandler(
      "/redfish/v1/Chassis/1/Actions/Chassis.Reset",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        int64_t size;
        auto buf = req->ReadRequestBytes(&size);
        ASSERT_THAT(size, Gt(0));
        auto read_request = nlohmann::json::parse(
            absl::string_view(buf.get(), size), /*cb=*/nullptr,
            /*allow_exceptions=*/false);
        ASSERT_FALSE(read_request.is_discarded());
        EXPECT_THAT(read_request, Eq(request_json));
        called = true;
        // Construct the success message.
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString(result_json.dump());
        req->Reply();
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/Chassis/1/Actions/Chassis.Reset",
                             endpoint_);
  req->body = request_json.dump();
  std::string body;
  MockIncrementalResponseHandler mock_handler;
  ON_CALL(mock_handler, IsCancelled()).WillByDefault(Return(false));

  testing::InSequence seq;
  EXPECT_CALL(mock_handler,
              OnResponseHeaders(Field(&HttpClient::HttpResponse::code, 200)))
      .WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(mock_handler, OnBodyData(Not(IsEmpty())))
      .WillRepeatedly([&body](absl::string_view part) {
        body.append(part);
        return absl::OkStatus();
      });

  auto result =
      curl_http_client_.PostIncremental(std::move(req), &mock_handler);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(nlohmann::json::parse(body, /*cb=*/nullptr, false), result_json);
}

TEST_F(CurlHttpClientTest, CanPatchIncremental) {
  auto request_json = nlohmann::json::parse(R"json({
  "Name": "TestName"
})json");
  auto result_json = nlohmann::json::parse(R"json({
    "@odata.context": "/redfish/v1/$metadata#Chassis.Chassis",
    "@odata.id": "/redfish/v1/Chassis/1",
    "@odata.type": "#Chassis.v1_10_0.Chassis",
    "Id": "chassis",
    "Name": "TestName",
    "Status": {
        "State": "StandbyOffline"
    }
})json");

  bool called = false;
  server_.AddHttpPatchHandler(
      "/redfish/v1/Chassis/1",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        int64_t size;
        auto buf = req->ReadRequestBytes(&size);
        ASSERT_THAT(size, Gt(0));
        auto read_request = nlohmann::json::parse(
            absl::string_view(buf.get(), size), /*cb=*/nullptr,
            /*allow_exceptions=*/false);
        ASSERT_FALSE(read_request.is_discarded());
        EXPECT_THAT(read_request, Eq(request_json));
        called = true;
        // Construct the success message.
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString(result_json.dump());
        req->Reply();
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/Chassis/1", endpoint_);
  req->body = request_json.dump();
  std::string body;
  MockIncrementalResponseHandler mock_handler;
  ON_CALL(mock_handler, IsCancelled()).WillByDefault(Return(false));

  testing::InSequence seq;
  EXPECT_CALL(mock_handler,
              OnResponseHeaders(Field(&HttpClient::HttpResponse::code, 200)))
      .WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(mock_handler, OnBodyData(Not(IsEmpty())))
      .WillRepeatedly([&body](absl::string_view part) {
        body.append(part);
        return absl::OkStatus();
      });

  auto result =
      curl_http_client_.PatchIncremental(std::move(req), &mock_handler);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(nlohmann::json::parse(body, /*cb=*/nullptr, false), result_json);
}

TEST_F(CurlHttpClientTest, CanDeleteIncremental) {
  auto result_json = nlohmann::json::parse(R"json({
    "@odata.context": "/redfish/v1/$metadata#Chassis.Chassis",
    "@odata.id": "/redfish/v1/Chassis/1",
    "@odata.type": "#Chassis.v1_10_0.Chassis",
    "Id": "chassis",
    "Name": "Name",
    "Status": {
        "State": "StandbyOffline"
    }
})json");

  bool called = false;
  server_.AddHttpDeleteHandler(
      "/redfish/v1/Chassis/1",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        called = true;
        // Construct the success message.
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString(result_json.dump());
        req->Reply();
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/Chassis/1", endpoint_);
  std::string body;
  MockIncrementalResponseHandler mock_handler;
  EXPECT_CALL(mock_handler, IsCancelled()).WillRepeatedly(Return(false));

  testing::InSequence seq;
  EXPECT_CALL(mock_handler,
              OnResponseHeaders(Field(&HttpClient::HttpResponse::code, 200)))
      .WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(mock_handler, OnBodyData(Not(IsEmpty())))
      .WillRepeatedly([&body](absl::string_view part) {
        body.append(part);
        return absl::OkStatus();
      });

  auto result =
      curl_http_client_.DeleteIncremental(std::move(req), &mock_handler);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(nlohmann::json::parse(body, /*cb=*/nullptr, false), result_json);
}

TEST_F(CurlHttpClientTest, DoesNotFollowRedirectByDefault) {
  FakeRedfishServer secondary_server(
      "barebones_session_auth/mockup.shar",
      absl::StrCat(GetTestTempUdsDirectory(), "/secondary.socket"));
  std::atomic<int> secondary_hits{0};
  secondary_server.AddHttpGetHandler(
      "/redirected",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        ++secondary_hits;
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString("{}");
        req->Reply();
      });

  const FakeRedfishServer::Config secondary_cfg = secondary_server.GetConfig();
  const std::string redirect_target = absl::StrFormat(
      "http://%s:%d/redirected", secondary_cfg.hostname, secondary_cfg.port);
  server_.AddHttpGetHandler(
      "/redfish/v1/redirect",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        req->AppendResponseHeader("Location", redirect_target);
        req->ReplyWithStatus(
            ::tensorflow::serving::net_http::HTTPStatusCode::MOVED_TEMP);
      });

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/redirect", endpoint_);
  absl::StatusOr<HttpClient::HttpResponse> result =
      curl_http_client_.Get(std::move(req));
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(302));
  EXPECT_THAT(secondary_hits.load(), Eq(0));
}

TEST_F(CurlHttpClientTest, FollowsRedirectWhenExplicitlyConfigured) {
  bool target_called = false;
  server_.AddHttpGetHandler(
      "/redfish/v1/target",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        target_called = true;
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString(R"json({"ok": true})json");
        req->Reply();
      });
  server_.AddHttpGetHandler(
      "/redfish/v1/redirect",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        req->AppendResponseHeader(
            "Location",
            absl::StrFormat("http://%s/redfish/v1/target", endpoint_));
        req->ReplyWithStatus(
            ::tensorflow::serving::net_http::HTTPStatusCode::MOVED_TEMP);
      });

  CurlHttpClient::Config config;
  config.follow_redirect = true;
  CurlHttpClient redirecting_client(LibCurlProxy::CreateInstance(),
                                    HttpCredential(), std::move(config));

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("%s/redfish/v1/redirect", endpoint_);
  absl::StatusOr<HttpClient::HttpResponse> result =
      redirecting_client.Get(std::move(req));
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(200));
  EXPECT_TRUE(target_called);
}

TEST_F(CurlHttpClientTest, RejectsUsernameInUrl) {
  FakeRedfishServer secondary_server(
      "barebones_session_auth/mockup.shar",
      absl::StrCat(GetTestTempUdsDirectory(), "/secondary_userinfo.socket"));
  std::atomic<int> secondary_hits{0};
  secondary_server.AddHttpGetHandler(
      "/redfish/v1",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        ++secondary_hits;
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString("{}");
        req->Reply();
      });

  const FakeRedfishServer::Config secondary_cfg = secondary_server.GetConfig();
  const std::vector<std::string> rejected_uris = {
      absl::StrFormat("http://user:password@%s/redfish/v1", endpoint_),
      absl::StrFormat("http://%s@%s:%d/redfish/v1", endpoint_,
                      secondary_cfg.hostname, secondary_cfg.port),
      absl::StrFormat("%s@%s:%d/redfish/v1", endpoint_, secondary_cfg.hostname,
                      secondary_cfg.port),
  };
  for (const std::string& uri : rejected_uris) {
    auto req = std::make_unique<HttpClient::HttpRequest>();
    req->uri = uri;
    absl::StatusOr<HttpClient::HttpResponse> result =
        curl_http_client_.Get(std::move(req));
    EXPECT_THAT(result.status().code(), Eq(absl::StatusCode::kInternal)) << uri;
  }
  EXPECT_THAT(secondary_hits.load(), Eq(0));
}

TEST_F(CurlHttpClientTest, SendsConfiguredBasicAuthHeader) {
  std::string observed_authorization;
  server_.AddHttpGetHandler(
      "/redfish/v1/auth_check",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        observed_authorization =
            std::string(req->GetRequestHeader("Authorization"));
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->WriteResponseString("{}");
        req->Reply();
      });

  CurlHttpClient authenticated_client(LibCurlProxy::CreateInstance(),
                                      GetSimpleCredential());
  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = absl::StrFormat("http://%s/redfish/v1/auth_check", endpoint_);
  absl::StatusOr<HttpClient::HttpResponse> result =
      authenticated_client.Get(std::move(req));
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(200));
  EXPECT_THAT(observed_authorization, Eq("Basic dXNlcjpwYXNzd29yZA=="));
}

// Ignores CURLOPT_MAXFILESIZE_LARGE, like libcurl versions before 8.4.0 do for
// responses without a Content-Length, so only CurlHttpClient's own body size
// check applies.
class LibCurlProxyWithoutMaxFileSize : public LibCurlProxy {
 public:
  using LibCurlProxy::curl_easy_setopt;
  CURLcode curl_easy_setopt(CURL* curl, CURLoption option,
                            curl_off_t param) override {
    if (option == CURLOPT_MAXFILESIZE_LARGE) {
      return CURLE_OK;
    }
    return LibCurlProxy::curl_easy_setopt(curl, option, param);
  }
};

constexpr size_t kLargeBodySize = 64 * 1024;

class CurlHttpClientMaxResponseBytesTest : public CurlHttpClientTest {
 protected:
  CurlHttpClientMaxResponseBytesTest() {
    server_.AddHttpGetHandler(
        "/redfish/v1/large",
        [](::tensorflow::serving::net_http::ServerRequestInterface* req) {
          req->WriteResponseString(std::string(kLargeBodySize, 'x'));
          req->Reply();
        });
  }

  std::unique_ptr<HttpClient::HttpRequest> LargeRequest() const {
    auto req = std::make_unique<HttpClient::HttpRequest>();
    req->uri = absl::StrFormat("%s/redfish/v1/large", endpoint_);
    return req;
  }

  static CurlHttpClient::Config ConfigWithLimit(uint64_t max_response_bytes) {
    CurlHttpClient::Config config;
    config.max_response_bytes = max_response_bytes;
    return config;
  }
};

TEST_F(CurlHttpClientMaxResponseBytesTest, NoLimitByDefault) {
  absl::StatusOr<HttpClient::HttpResponse> result =
      curl_http_client_.Get(LargeRequest());
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->body.size(), Eq(kLargeBodySize));
}

TEST_F(CurlHttpClientMaxResponseBytesTest, AllowsBodyAtLimit) {
  CurlHttpClient client(LibCurlProxy::CreateInstance(), HttpCredential(),
                        ConfigWithLimit(kLargeBodySize));
  absl::StatusOr<HttpClient::HttpResponse> result = client.Get(LargeRequest());
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->code, Eq(200));
  EXPECT_THAT(result->body.size(), Eq(kLargeBodySize));
}

TEST_F(CurlHttpClientMaxResponseBytesTest, RejectsLargerBody) {
  CurlHttpClient client(LibCurlProxy::CreateInstance(), HttpCredential(),
                        ConfigWithLimit(kLargeBodySize - 1));
  absl::StatusOr<HttpClient::HttpResponse> result = client.Get(LargeRequest());
  EXPECT_THAT(result.status().code(), Eq(absl::StatusCode::kResourceExhausted))
      << result.status();
}

TEST_F(CurlHttpClientMaxResponseBytesTest,
       AllowsBodyAtLimitWhenLibcurlIgnoresLimit) {
  CurlHttpClient client(std::make_unique<LibCurlProxyWithoutMaxFileSize>(),
                        HttpCredential(), ConfigWithLimit(kLargeBodySize));
  absl::StatusOr<HttpClient::HttpResponse> result = client.Get(LargeRequest());
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(result->body.size(), Eq(kLargeBodySize));
}

TEST_F(CurlHttpClientMaxResponseBytesTest,
       RejectsLargerBodyWhenLibcurlIgnoresLimit) {
  CurlHttpClient client(std::make_unique<LibCurlProxyWithoutMaxFileSize>(),
                        HttpCredential(), ConfigWithLimit(kLargeBodySize - 1));
  absl::StatusOr<HttpClient::HttpResponse> result = client.Get(LargeRequest());
  EXPECT_THAT(result.status().code(), Eq(absl::StatusCode::kResourceExhausted))
      << result.status();
}

TEST_F(CurlHttpClientMaxResponseBytesTest, GetIncrementalIgnoresLimit) {
  CurlHttpClient client(LibCurlProxy::CreateInstance(), HttpCredential(),
                        ConfigWithLimit(kLargeBodySize - 1));
  size_t delivered_bytes = 0;
  MockIncrementalResponseHandler mock_handler;
  EXPECT_CALL(mock_handler, IsCancelled()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_handler, OnResponseHeaders)
      .WillRepeatedly(Return(absl::OkStatus()));
  EXPECT_CALL(mock_handler, OnBodyData)
      .WillRepeatedly([&delivered_bytes](absl::string_view part) {
        delivered_bytes += part.size();
        return absl::OkStatus();
      });
  absl::Status result = client.GetIncremental(LargeRequest(), &mock_handler);
  EXPECT_TRUE(result.ok()) << result;
  EXPECT_THAT(delivered_bytes, Eq(kLargeBodySize));
}

// Records the value passed for CURLOPT_MAXFILESIZE_LARGE, if any.
class LibCurlProxyRecordingMaxFileSize : public LibCurlProxy {
 public:
  explicit LibCurlProxyRecordingMaxFileSize(
      std::optional<curl_off_t>* max_file_size)
      : max_file_size_(max_file_size) {}

  using LibCurlProxy::curl_easy_setopt;
  CURLcode curl_easy_setopt(CURL* curl, CURLoption option,
                            curl_off_t param) override {
    if (option == CURLOPT_MAXFILESIZE_LARGE) {
      *max_file_size_ = param;
    }
    return LibCurlProxy::curl_easy_setopt(curl, option, param);
  }

 private:
  std::optional<curl_off_t>* max_file_size_;
};

TEST_F(CurlHttpClientMaxResponseBytesTest, SetsLibcurlMaxFileSize) {
  std::optional<curl_off_t> max_file_size;
  CurlHttpClient client(
      std::make_unique<LibCurlProxyRecordingMaxFileSize>(&max_file_size),
      HttpCredential(), ConfigWithLimit(kLargeBodySize - 1));
  absl::StatusOr<HttpClient::HttpResponse> result = client.Get(LargeRequest());
  EXPECT_THAT(result.status().code(), Eq(absl::StatusCode::kResourceExhausted))
      << result.status();
  EXPECT_THAT(max_file_size,
              Optional(Eq(static_cast<curl_off_t>(kLargeBodySize - 1))));
}

TEST_F(CurlHttpClientMaxResponseBytesTest, NoLibcurlMaxFileSizeByDefault) {
  std::optional<curl_off_t> max_file_size;
  CurlHttpClient client(
      std::make_unique<LibCurlProxyRecordingMaxFileSize>(&max_file_size),
      HttpCredential());
  absl::StatusOr<HttpClient::HttpResponse> result = client.Get(LargeRequest());
  ASSERT_TRUE(result.ok()) << result.status().message();
  EXPECT_THAT(max_file_size, Eq(std::nullopt));
}

TEST_F(CurlHttpClientMaxResponseBytesTest,
       NoLibcurlMaxFileSizeForIncrementalRequests) {
  std::optional<curl_off_t> max_file_size;
  CurlHttpClient client(
      std::make_unique<LibCurlProxyRecordingMaxFileSize>(&max_file_size),
      HttpCredential(), ConfigWithLimit(kLargeBodySize - 1));
  MockIncrementalResponseHandler mock_handler;
  EXPECT_CALL(mock_handler, IsCancelled()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_handler, OnResponseHeaders)
      .WillRepeatedly(Return(absl::OkStatus()));
  EXPECT_CALL(mock_handler, OnBodyData)
      .WillRepeatedly(Return(absl::OkStatus()));
  absl::Status result = client.GetIncremental(LargeRequest(), &mock_handler);
  EXPECT_TRUE(result.ok()) << result;
  EXPECT_THAT(max_file_size, Eq(std::nullopt));
}

TEST(CurlHttpClientTlsTest, VerifiesPeerAndHostByDefault) {
  auto libcurl = std::make_unique<RecordingLibCurl>();
  RecordingLibCurl* libcurl_ptr = libcurl.get();
  CurlHttpClient client(std::move(libcurl), HttpCredential());

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = "https://example.com/redfish/v1";
  EXPECT_FALSE(client.Get(std::move(req)).ok());

  EXPECT_THAT(libcurl_ptr->LastValue(CURLOPT_SSL_VERIFYPEER),
              Optional(VariantWith<bool>(true)));
  EXPECT_THAT(libcurl_ptr->LastValue(CURLOPT_SSL_VERIFYHOST),
              Optional(VariantWith<uint64_t>(2)));
}

TEST(CurlHttpClientTlsTest, InsecureSkipVerifyDisablesVerification) {
  auto libcurl = std::make_unique<RecordingLibCurl>();
  RecordingLibCurl* libcurl_ptr = libcurl.get();
  HttpCredential creds;
  creds.set_insecure_skip_verify(true);
  CurlHttpClient client(std::move(libcurl), std::move(creds));

  auto req = std::make_unique<HttpClient::HttpRequest>();
  req->uri = "https://example.com/redfish/v1";
  EXPECT_FALSE(client.Get(std::move(req)).ok());

  EXPECT_THAT(libcurl_ptr->LastValue(CURLOPT_SSL_VERIFYPEER),
              Optional(VariantWith<bool>(false)));
  EXPECT_THAT(libcurl_ptr->LastValue(CURLOPT_SSL_VERIFYHOST),
              Optional(VariantWith<uint64_t>(0)));
}
}  // namespace
}  // namespace ecclesia
