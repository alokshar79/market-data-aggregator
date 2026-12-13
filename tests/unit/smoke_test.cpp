#include "mda/version.hpp"

#include <gtest/gtest.h>

TEST(Smoke, LibraryLinksAndReportsVersion) {
  EXPECT_EQ(mda::version(), "0.1.0");
}
