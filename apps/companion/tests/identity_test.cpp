#include <gtest/gtest.h>

#include "tls.h"

namespace remotewm::companion::tls {

TEST(ControllerIdentity, GeneratedCertificateLoadsWithItsKey) {
    auto identity = generateIdentity("test-controller");
    ASSERT_TRUE(identity);
    auto fingerprint = fingerprintOfPem(identity->certificatePem);
    ASSERT_TRUE(fingerprint);
    EXPECT_EQ(fingerprint->size(), 64u);
    EXPECT_TRUE(Context::create(*identity, false));
}

}  // namespace remotewm::companion::tls
