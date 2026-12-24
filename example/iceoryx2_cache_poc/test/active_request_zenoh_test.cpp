// Tests active_request_zenoh.hpp's respond() with real zenoh sessions, one
// per side, over a loopback TCP link: answering a query whose client is no
// longer waiting must neither throw (which would end the daemon) nor keep
// later queries from being answered. Needs zenoh, but no NATS server.
#include "../src/active_request_zenoh.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace poc {
namespace {

using Bytes = std::vector<std::uint8_t>;
using namespace std::chrono_literals;

// Not the daemon's default port, so a running demo doesn't get in the way.
constexpr auto kEndpoint = "[\"tcp/127.0.0.1:17448\"]";

zenoh::Session open_session(const std::string& endpoint_kind) {
    auto config = zenoh::Config::create_default();
    config.insert_json5("scouting/multicast/enabled", "false");
    config.insert_json5(endpoint_kind + "/endpoints", kEndpoint);
    return zenoh::Session::open(std::move(config));
}

class ActiveRequestZenohTest : public ::testing::Test {
protected:
    using Replies = zenoh::channels::FifoHandler<zenoh::Reply>;

    static Replies send(zenoh::Session& client, std::uint8_t request, std::uint64_t timeout_ms) {
        auto options = zenoh::Session::GetOptions::create_default();
        options.payload = zenoh::Bytes(Bytes{request});
        options.timeout_ms = timeout_ms;
        return client.get(zenoh::KeyExpr(kKey), "", zenoh::channels::FifoChannel(1), std::move(options));
    }

    // The next query to reach the server, checked to be `request`.
    zenoh::Query receive(std::uint8_t request) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (std::chrono::steady_clock::now() < deadline) {
            auto received = queryable_.handler().try_recv();
            if (auto* query = std::get_if<zenoh::Query>(&received)) {
                EXPECT_EQ(query->get_payload()->get().as_vector(), Bytes{request});
                return std::move(*query);
            }
            std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error("no query arrived");
    }

    // Responds and drops the query, as the daemon does: zenoh only delivers a
    // reply once the query is gone.
    static void answer(zenoh::Query query, std::uint8_t response) { respond(query, Bytes{response}); }

    // A client that is still waiting gets its answer.
    void expect_still_serving() {
        auto client = open_session("connect");
        auto replies = send(client, 2, 10000);
        answer(receive(2), 3);
        auto received = replies.recv();
        auto* reply = std::get_if<zenoh::Reply>(&received);
        ASSERT_NE(reply, nullptr);
        ASSERT_TRUE(reply->is_ok());
        EXPECT_EQ(reply->get_ok().get_payload().as_vector(), Bytes{3});
    }

    static constexpr auto kKey = "multi_index_lru/active_request_zenoh_test";
    zenoh::Session server_ = open_session("listen");
    zenoh::Queryable<zenoh::channels::FifoHandler<zenoh::Query>> queryable_ =
        server_.declare_queryable(zenoh::KeyExpr(kKey), zenoh::channels::FifoChannel(4));
};

TEST_F(ActiveRequestZenohTest, AnswersAWaitingClient) { expect_still_serving(); }

TEST_F(ActiveRequestZenohTest, SurvivesAClientThatTimedOut) {
    auto client = open_session("connect");
    auto replies = send(client, 1, 200);
    auto query = receive(1);

    // Wait for the client to give up: it gets an error reply or none at all.
    auto received = replies.recv();
    auto* reply = std::get_if<zenoh::Reply>(&received);
    ASSERT_TRUE(reply == nullptr || !reply->is_ok());

    EXPECT_NO_THROW(answer(std::move(query), 9));
    expect_still_serving();
}

TEST_F(ActiveRequestZenohTest, SurvivesAClientThatDisconnected) {
    std::optional<zenoh::Session> client(open_session("connect"));
    std::optional<Replies> replies(send(*client, 1, 10000));
    auto query = receive(1);

    replies.reset();
    client->close();
    client.reset();
    std::this_thread::sleep_for(200ms);  // let the server notice

    EXPECT_NO_THROW(answer(std::move(query), 9));
    expect_still_serving();
}

}  // namespace
}  // namespace poc
