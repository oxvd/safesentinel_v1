#include "core/redact.hpp"

#include <gtest/gtest.h>

#include <string>

using namespace sentinel::core::redact;

TEST(RedactTest, IdentifiesSensitiveKeys) {
  EXPECT_TRUE(is_sensitive_key("password"));
  EXPECT_TRUE(is_sensitive_key("PASSWORD"));
  EXPECT_TRUE(is_sensitive_key("password_hash"));
  EXPECT_TRUE(is_sensitive_key("bot_token"));
  EXPECT_TRUE(is_sensitive_key("Authorization"));
  EXPECT_TRUE(is_sensitive_key("apiKey"));
  EXPECT_TRUE(is_sensitive_key("X-Api-Key"));
  EXPECT_TRUE(is_sensitive_key("headers.Authorization"));
  EXPECT_TRUE(is_sensitive_key("SAFE_SENTINEL_ERP_WEBHOOK_SECRET"));
  EXPECT_TRUE(is_sensitive_key("client_secret"));
  EXPECT_TRUE(is_sensitive_key("master_key"));
  EXPECT_TRUE(is_sensitive_key("masterKey"));
  EXPECT_TRUE(is_sensitive_key("accessKey"));
  EXPECT_TRUE(is_sensitive_key("privateKey"));
  EXPECT_TRUE(is_sensitive_key("sessionKey"));
  EXPECT_TRUE(is_sensitive_key("signingKey"));
  EXPECT_TRUE(is_sensitive_key("encryptionKey"));
  EXPECT_TRUE(is_sensitive_key("clientSecret"));
  EXPECT_FALSE(is_sensitive_key("botTokenEnv"));

  EXPECT_FALSE(is_sensitive_key("url"));
  EXPECT_FALSE(is_sensitive_key("url_env"));
  EXPECT_FALSE(is_sensitive_key("bot_token_env"));
  EXPECT_FALSE(is_sensitive_key("secret_env"));
  EXPECT_FALSE(is_sensitive_key("chat_id"));
  EXPECT_FALSE(is_sensitive_key("name"));
  EXPECT_FALSE(is_sensitive_key("event_id"));
}

TEST(RedactTest, RedactsUrlCredentials) {
  EXPECT_EQ(text("rtsp://admin:hunter2@10.0.0.5:554/stream1"),
            "rtsp://***REDACTED***@10.0.0.5:554/stream1");
  EXPECT_EQ(text("rtsp://admin:p%40ss@cam.local/live"), "rtsp://***REDACTED***@cam.local/live");
  EXPECT_EQ(text("rtsp://user@cam.local/live"), "rtsp://***REDACTED***@cam.local/live");
  EXPECT_EQ(text("https://example.com/a?b=c"), "https://example.com/a?b=c");
  EXPECT_EQ(text("see rtsp://u:p@host/path and http://h/x"), 
            "see rtsp://***REDACTED***@host/path and http://h/x");
}

TEST(RedactTest, RedactsTelegramBotTokens) {
  EXPECT_EQ(text("https://api.telegram.org/bot123456:AAHdqTcvCH1vGWJxfSeofSAs0K5PALDsaw/sendPhoto"),
            "https://api.telegram.org/***REDACTED***/sendPhoto");
  EXPECT_EQ(text("bot987654:abcdefghij"), "***REDACTED***");
  EXPECT_EQ(text("token=bot987654:abcdefghij"), "token=***REDACTED***");
  // Too short after the colon to be a Telegram token: left untouched.
  EXPECT_EQ(text("bot42:short"), "bot42:short");
  // Word-boundary guard: "bot" inside another word is not a bot token.
  EXPECT_EQ(text("robot123:abcdefghij"), "robot123:abcdefghij");
  EXPECT_EQ(text("my_bot123:abcdefghij"), "my_bot123:abcdefghij");
  EXPECT_EQ(text("{\"word\":\"cabot123:abcdefghij\"}"),
            "{\"word\":\"cabot123:abcdefghij\"}");
}

TEST(RedactTest, RedactsKeyValueAssignments) {
  EXPECT_EQ(text("token=abc123&x=1"), "token=***REDACTED***&x=1");
  EXPECT_EQ(text("https://h/x?api_key=SECRET123&y=2"), "https://h/x?api_key=***REDACTED***&y=2");
  EXPECT_EQ(text("password=hunter2,user=bob"), "password=***REDACTED***,user=bob");
  EXPECT_EQ(text("Authorization: Bearer abc.def"), "Authorization: ***REDACTED***");
  EXPECT_EQ(text("bot_token_env=SAFE_SENTINEL_TELEGRAM_BOT_TOKEN"),
            "bot_token_env=SAFE_SENTINEL_TELEGRAM_BOT_TOKEN");
  EXPECT_EQ(text("normal log line without secrets"), "normal log line without secrets");
}

TEST(RedactTest, RedactsQuotedAssignmentsInFreeText) {
  EXPECT_EQ(text("{\"password\":\"hunter2\",\"name\":\"bob\"}"),
            "{\"password\":\"***REDACTED***\",\"name\":\"bob\"}");
  EXPECT_EQ(text("{\"nested\":{\"token\": \"abc\", \"ok\": 1}}"),
            "{\"nested\":{\"token\": \"***REDACTED***\", \"ok\": 1}}");
}

TEST(RedactTest, RedactsCamelCaseKeysAndUnterminatedQuotedValues) {
  EXPECT_EQ(text("{\"masterKey\":\"abc\",\"accessKey\":\"def\",\"ok\":1}"),
            "{\"masterKey\":\"***REDACTED***\",\"accessKey\":\"***REDACTED***\",\"ok\":1}");
  EXPECT_EQ(text("password=\"hunter2"), "password=\"***REDACTED***");
  EXPECT_EQ(text("password=\"hunter2 and rest"), "password=\"***REDACTED***");
  EXPECT_EQ(text("{\"privateKey\":\"unterminated"), "{\"privateKey\":\"***REDACTED***");

  nlohmann::json value = {{"masterKey", "a"},
                          {"accessKey", "b"},
                          {"privateKey", "c"},
                          {"sessionKey", "d"},
                          {"signingKey", "e"},
                          {"encryptionKey", "f"},
                          {"plain", "keep"}};
  const nlohmann::json redacted = json_copy(value);
  EXPECT_EQ(redacted.at("masterKey"), "***REDACTED***");
  EXPECT_EQ(redacted.at("accessKey"), "***REDACTED***");
  EXPECT_EQ(redacted.at("privateKey"), "***REDACTED***");
  EXPECT_EQ(redacted.at("sessionKey"), "***REDACTED***");
  EXPECT_EQ(redacted.at("signingKey"), "***REDACTED***");
  EXPECT_EQ(redacted.at("encryptionKey"), "***REDACTED***");
  EXPECT_EQ(redacted.at("plain"), "keep");
}

TEST(RedactTest, JsonRedactionIsRecursive) {
  nlohmann::json config = {
      {"site", {{"name", "North Logistics Yard"}, {"timezone", "Asia/Kolkata"}}},
      {"cameras",
       nlohmann::json::array({{{"id", "cam1"},
                               {"stream", {{"url", "rtsp://admin:pw@10.0.0.5/live"}}},
                               {"status", "ok"}}})},
      {"alert_channels",
       {{"telegram_security",
         {{"bot_token", "123:abc"}, {"bot_token_env", "SAFE_SENTINEL_TELEGRAM_BOT_TOKEN"}}}}},
      {"headers", {{"Authorization", "Bearer xyz"}, {"X-Request-Id", "42"}}},
      {"count", 7},
      {"plain_url", "https://example.com/path"}};

  const nlohmann::json redacted = json_copy(config);

  EXPECT_EQ(redacted.at("site").at("name"), "North Logistics Yard");
  EXPECT_EQ(redacted.at("cameras").at(0).at("id"), "cam1");
  EXPECT_EQ(redacted.at("cameras").at(0).at("stream").at("url"),
            "rtsp://***REDACTED***@10.0.0.5/live");
  EXPECT_EQ(redacted.at("alert_channels").at("telegram_security").at("bot_token"),
            "***REDACTED***");
  EXPECT_EQ(redacted.at("alert_channels").at("telegram_security").at("bot_token_env"),
            "SAFE_SENTINEL_TELEGRAM_BOT_TOKEN");
  EXPECT_EQ(redacted.at("headers").at("Authorization"), "***REDACTED***");
  EXPECT_EQ(redacted.at("headers").at("X-Request-Id"), "42");
  EXPECT_EQ(redacted.at("count"), 7);
  EXPECT_EQ(redacted.at("plain_url"), "https://example.com/path");

  // Copy does not mutate the input.
  EXPECT_EQ(config.at("headers").at("Authorization"), "Bearer xyz");
  EXPECT_EQ(config.at("alert_channels").at("telegram_security").at("bot_token"), "123:abc");
}

TEST(RedactTest, JsonRedactionBoundsNestingDepth) {
  nlohmann::json nested = nlohmann::json::object();
  nested["password"] = "deep-secret";
  for (std::size_t i = 0; i < kMaxJsonDepth + 8U; ++i) {
    nested = nlohmann::json{{"child", std::move(nested)}};
  }
  const nlohmann::json redacted = json_copy(nested);
  const std::string dumped = redacted.dump();
  EXPECT_EQ(dumped.find("deep-secret"), std::string::npos);
  EXPECT_NE(dumped.find(kMarker), std::string::npos);
}

TEST(RedactTest, JsonRedactionIsIdempotent) {
  nlohmann::json value = {{"secret", "abc"}, {"msg", "token=xyz&a=1"}};
  json_in_place(value);
  const nlohmann::json once = value;
  json_in_place(value);
  EXPECT_EQ(value, once);
}
