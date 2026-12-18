#include <chrono>

#include <userver/utest/http_client.hpp>
#include <userver/utest/utest.hpp>

#include "clients/http_clients.hpp"

namespace gateway {

namespace {

using namespace std::chrono_literals;

// Nothing listens there: the connection is refused, as with a k8s Service that has no pods.
constexpr auto kClosedUrl = "http://127.0.0.1:1";

}

UTEST(HttpClientsTest, RefusedConnectionMeansServiceUnavailable) {
    const auto http = userver::utest::CreateHttpClient();
    const LoyaltyClient loyalty(*http, kClosedUrl, 1s);
    EXPECT_THROW(loyalty.GetLoyalty("Test Max"), ServiceUnavailable);
}

}
