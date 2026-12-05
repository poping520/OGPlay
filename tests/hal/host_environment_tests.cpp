#include <doctest/doctest.h>

#include <array>
#include <filesystem>
#include <string>

#include "ogplay/hal/host_environment.h"

#if defined(__linux__) && !defined(__ANDROID__) && OGPLAY_TEST_HAS_SDL3
#include <SDL3/SDL_hints.h>
#endif

TEST_CASE("host application identity validates before changing the process identity") {
    using ogplay::hal::SetHostApplicationIdentity;
    CHECK_THROWS_AS(SetHostApplicationIdentity(""), std::invalid_argument);
    CHECK_THROWS_AS(SetHostApplicationIdentity("invalid identity"), std::invalid_argument);
    CHECK_THROWS_AS(SetHostApplicationIdentity(std::string(129, 'x')), std::invalid_argument);
    CHECK_NOTHROW(SetHostApplicationIdentity("OGPlay.Test-1"));
#if defined(__linux__) && !defined(__ANDROID__) && OGPLAY_TEST_HAS_SDL3
    const auto* identity = SDL_GetHint(SDL_HINT_APP_ID);
    REQUIRE(identity);
    CHECK(std::string(identity) == "OGPlay.Test-1");
    SDL_ResetHint(SDL_HINT_APP_ID);
#endif
}

TEST_CASE("host environment overrides restore nested process state") {
    constexpr auto name = "OGPLAY_TEST_SCOPED_HOST_ENVIRONMENT";
    const auto initial = ogplay::hal::HostEnvironmentValue(name);
    {
        const std::array outer{ogplay::hal::HostEnvironmentOverride{name, std::string("outer")}};
        ogplay::hal::ScopedHostEnvironment outer_scope(outer);
        CHECK(ogplay::hal::HostEnvironmentValue(name) == "outer");
        {
            const std::array inner{ogplay::hal::HostEnvironmentOverride{name, std::string("inner")}};
            ogplay::hal::ScopedHostEnvironment inner_scope(inner);
            CHECK(ogplay::hal::HostEnvironmentValue(name) == "inner");
        }
        CHECK(ogplay::hal::HostEnvironmentValue(name) == "outer");
    }
    CHECK(ogplay::hal::HostEnvironmentValue(name) == initial);
}

TEST_CASE("host environment rejects an invalid override set atomically") {
    constexpr auto name = "OGPLAY_TEST_INVALID_HOST_ENVIRONMENT";
    const auto initial = ogplay::hal::HostEnvironmentValue(name);
    const std::array duplicate{ogplay::hal::HostEnvironmentOverride{name, std::string("first")},
                               ogplay::hal::HostEnvironmentOverride{name, std::string("second")}};
    const auto create_duplicate_scope = [&duplicate] { ogplay::hal::ScopedHostEnvironment scope(duplicate); };
    CHECK_THROWS_AS(create_duplicate_scope(), std::invalid_argument);
    CHECK(ogplay::hal::HostEnvironmentValue(name) == initial);
}

TEST_CASE("host executable directory is absolute and contains the test binary") {
    const auto executable = ogplay::hal::HostExecutablePath();
    const auto directory = ogplay::hal::HostExecutableDirectory();
    CHECK(executable.is_absolute());
    CHECK(std::filesystem::is_regular_file(executable));
    CHECK(executable.parent_path() == directory);
    CHECK(directory.is_absolute());
    CHECK(std::filesystem::is_directory(directory));
}

TEST_CASE("host environment supports portable mode only on Windows") {
#if defined(_WIN32)
    CHECK(ogplay::hal::HostSupportsPortableMode());
#else
    CHECK_FALSE(ogplay::hal::HostSupportsPortableMode());
#endif
}
