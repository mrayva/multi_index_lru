#include "../src/config.hpp"

#include <gtest/gtest.h>

#include <cstdlib>

namespace poc::config {
namespace {

// setenv/unsetenv touch real process environment -- scope each test to its
// own env var name so tests can't interfere with each other or leak state.
class ConfigTest : public ::testing::Test {
protected:
    void TearDown() override { unsetenv("MIL_TEST_CONFIG_XYZ"); }
};

// --- take_flag ---------------------------------------------------------

TEST(TakeFlag, TwoTokenFormIsFoundAndRemoved) {
    std::vector<std::string> args{"get", "--service-name", "custom", "name", "alice"};
    auto value = take_flag(args, "--service-name");
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(*value, "custom");
    EXPECT_EQ(args, (std::vector<std::string>{"get", "name", "alice"}));
}

TEST(TakeFlag, EqualsFormIsFoundAndRemoved) {
    std::vector<std::string> args{"get", "--service-name=custom", "name", "alice"};
    auto value = take_flag(args, "--service-name");
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(*value, "custom");
    EXPECT_EQ(args, (std::vector<std::string>{"get", "name", "alice"}));
}

TEST(TakeFlag, AbsentFlagReturnsNulloptAndLeavesArgsUntouched) {
    std::vector<std::string> args{"get", "name", "alice"};
    auto value = take_flag(args, "--service-name");
    EXPECT_FALSE(value.has_value());
    EXPECT_EQ(args, (std::vector<std::string>{"get", "name", "alice"}));
}

TEST(TakeFlag, MissingValueThrows) {
    std::vector<std::string> args{"get", "--service-name"};
    EXPECT_THROW(take_flag(args, "--service-name"), std::runtime_error);
}

TEST(TakeFlag, OnlyMatchesExactFlagNotAPrefixOfAnotherFlag) {
    // "--name-bucket" must not be matched when looking for "--id-bucket".
    std::vector<std::string> args{"--name-bucket", "mil_by_name"};
    auto value = take_flag(args, "--id-bucket");
    EXPECT_FALSE(value.has_value());
    EXPECT_EQ(args, (std::vector<std::string>{"--name-bucket", "mil_by_name"}));
}

// --- resolve_* precedence: CLI flag > env var > default -----------------

TEST_F(ConfigTest, ResolveStrPrefersFlagOverEnvOverDefault) {
    setenv("MIL_TEST_CONFIG_XYZ", "from-env", 1);
    std::vector<std::string> args{"--x", "from-flag"};
    EXPECT_EQ(resolve_str(args, "--x", "MIL_TEST_CONFIG_XYZ", "from-default"), "from-flag");
}

TEST_F(ConfigTest, ResolveStrFallsBackToEnvWhenNoFlag) {
    setenv("MIL_TEST_CONFIG_XYZ", "from-env", 1);
    std::vector<std::string> args{};
    EXPECT_EQ(resolve_str(args, "--x", "MIL_TEST_CONFIG_XYZ", "from-default"), "from-env");
}

TEST_F(ConfigTest, ResolveStrFallsBackToDefaultWhenNeitherGiven) {
    std::vector<std::string> args{};
    EXPECT_EQ(resolve_str(args, "--x", "MIL_TEST_CONFIG_XYZ", "from-default"), "from-default");
}

TEST_F(ConfigTest, ResolveU16ParsesFlagAndEnv) {
    std::vector<std::string> args{"--port", "4222"};
    EXPECT_EQ(resolve_u16(args, "--port", "MIL_TEST_CONFIG_XYZ", 9999), 4222);

    setenv("MIL_TEST_CONFIG_XYZ", "1234", 1);
    std::vector<std::string> empty_args{};
    EXPECT_EQ(resolve_u16(empty_args, "--port", "MIL_TEST_CONFIG_XYZ", 9999), 1234);
}

TEST_F(ConfigTest, ResolveSizeParsesFlagAndEnv) {
    std::vector<std::string> args{"--capacity", "5000"};
    EXPECT_EQ(resolve_size(args, "--capacity", "MIL_TEST_CONFIG_XYZ", 1000u), 5000u);

    std::vector<std::string> empty_args{};
    EXPECT_EQ(resolve_size(empty_args, "--capacity", "MIL_TEST_CONFIG_XYZ", 1000u), 1000u);
}

TEST_F(ConfigTest, ResolveIntParsesFlagAndEnv) {
    std::vector<std::string> args{"--threshold", "7"};
    EXPECT_EQ(resolve_int(args, "--threshold", "MIL_TEST_CONFIG_XYZ", 3), 7);
}

TEST_F(ConfigTest, ResolveMillisParsesFlagAndEnv) {
    std::vector<std::string> args{"--timeout-ms", "500"};
    EXPECT_EQ(resolve_millis(args, "--timeout-ms", "MIL_TEST_CONFIG_XYZ", 3000), std::chrono::milliseconds(500));

    std::vector<std::string> empty_args{};
    EXPECT_EQ(resolve_millis(empty_args, "--timeout-ms", "MIL_TEST_CONFIG_XYZ", 3000), std::chrono::milliseconds(3000));
}

TEST_F(ConfigTest, ResolveBoolPrefersFlagOverEnvOverDefault) {
    setenv("MIL_TEST_CONFIG_XYZ", "false", 1);
    std::vector<std::string> args{"--allow-writes", "true"};
    EXPECT_TRUE(resolve_bool(args, "--allow-writes", "MIL_TEST_CONFIG_XYZ", false))
        << "a CLI flag must win over a conflicting env var";
}

TEST_F(ConfigTest, ResolveBoolFallsBackToEnvWhenNoFlag) {
    setenv("MIL_TEST_CONFIG_XYZ", "1", 1);
    std::vector<std::string> empty_args{};
    EXPECT_TRUE(resolve_bool(empty_args, "--allow-writes", "MIL_TEST_CONFIG_XYZ", false));
}

TEST_F(ConfigTest, ResolveBoolFallsBackToDefaultWhenNeitherGiven) {
    std::vector<std::string> empty_args{};
    EXPECT_FALSE(resolve_bool(empty_args, "--allow-writes", "MIL_TEST_CONFIG_XYZ", false));
    EXPECT_TRUE(resolve_bool(empty_args, "--allow-writes", "MIL_TEST_CONFIG_XYZ", true));
}

TEST_F(ConfigTest, ResolveBoolAcceptsEachRecognizedSpellingCaseInsensitively) {
    for (const char* truthy : {"1", "true", "TRUE", "True", "yes", "YES"}) {
        std::vector<std::string> args{"--flag", truthy};
        EXPECT_TRUE(resolve_bool(args, "--flag", "MIL_TEST_CONFIG_XYZ", false)) << "input was \"" << truthy << "\"";
    }
    for (const char* falsy : {"0", "false", "FALSE", "False", "no", "NO"}) {
        std::vector<std::string> args{"--flag", falsy};
        EXPECT_FALSE(resolve_bool(args, "--flag", "MIL_TEST_CONFIG_XYZ", true)) << "input was \"" << falsy << "\"";
    }
}

TEST_F(ConfigTest, ResolveBoolThrowsOnUnrecognizedValue) {
    std::vector<std::string> args{"--allow-writes", "maybe"};
    EXPECT_THROW(resolve_bool(args, "--allow-writes", "MIL_TEST_CONFIG_XYZ", false), std::runtime_error);
}

TEST_F(ConfigTest, IntegersOutOfRangeNegativeOrWithTrailingGarbageThrow) {
    for (const char* bad : {"70000", "-1", "4222abc", "", " 1"}) {
        std::vector<std::string> args{"--port", bad};
        EXPECT_THROW(resolve_u16(args, "--port", "MIL_TEST_CONFIG_XYZ", 1), std::runtime_error) << bad;
    }
    std::vector<std::string> args{"--cap", "-1"};
    EXPECT_THROW(resolve_size(args, "--cap", "MIL_TEST_CONFIG_XYZ", 1), std::runtime_error);
    setenv("MIL_TEST_CONFIG_XYZ", "12ms", 1);
    std::vector<std::string> none;
    EXPECT_THROW(resolve_millis(none, "--ttl", "MIL_TEST_CONFIG_XYZ", 1), std::runtime_error);
}

TEST_F(ConfigTest, ResolveBoolTreatsABareFlagAsTrueAndLeavesOtherArgsAlone) {
    std::vector<std::string> last{"--allow-writes"};
    EXPECT_TRUE(resolve_bool(last, "--allow-writes", "MIL_TEST_CONFIG_XYZ", false));
    EXPECT_TRUE(last.empty());

    std::vector<std::string> followed{"--allow-writes", "--depth=5"};
    EXPECT_TRUE(resolve_bool(followed, "--allow-writes", "MIL_TEST_CONFIG_XYZ", false));
    EXPECT_EQ(followed, (std::vector<std::string>{"--depth=5"}));
}

}  // namespace
}  // namespace poc::config
