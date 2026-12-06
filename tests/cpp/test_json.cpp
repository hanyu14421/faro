// Faro test suite — control-protocol JSON helper tests.
// SPDX-License-Identifier: MIT
#include "ipc/json.hpp"

#include <cstdio>
#include <string>

namespace {

int failures = 0;

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr); \
        failures++; \
    } \
} while (0)

void test_round_trip_escaping()
{
    const std::string original = "quote: \" slash: \\ line:\n tab:\t";
    const std::string encoded = faro::make_object({{"message", original}});
    faro::Fields fields;

    CHECK(faro::parse_object(encoded, fields));
    CHECK(fields.size() == 1u);
    CHECK(fields["message"] == original);
    CHECK(faro::quote(original) == encoded.substr(encoded.find(':') + 1,
                                                   encoded.size() - encoded.find(':') - 2));
}

void test_scalar_values_and_whitespace()
{
    faro::Fields fields;
    CHECK(faro::parse_object("  { \"pid\" : 123, \"ready\" : true }  ", fields));
    CHECK(fields["pid"] == "123");
    CHECK(fields["ready"] == "true");
}

void test_valid_edge_cases()
{
    faro::Fields fields;
    CHECK(faro::parse_object("{}", fields));
    CHECK(faro::parse_object("{\"arr\":[1,2],\"name\":\"x\"}", fields));
    CHECK(fields["arr"] == "[1,2]");
    CHECK(fields["name"] == "x");
    CHECK(faro::parse_object("{\"key\":\"\\u0041\"}", fields));
    CHECK(fields["key"] == "A");
    CHECK(faro::parse_object("{\"empty\":\"\"}", fields));
    CHECK(fields["empty"].empty());
    /* A surrogate pair is one Unicode scalar; storing only the two halves
     * would make the decoded text invalid UTF-8 and reject valid JSON. */
    CHECK(faro::parse_object("{\"emoji\":\"\\uD83D\\uDE00\"}", fields));
    CHECK(fields["emoji"] == "\xF0\x9F\x98\x80");
    CHECK(faro::parse_object("{\"v\":[{\"a\":[1,true,null]}]}", fields));
    CHECK(fields["v"] == "[{\"a\":[1,true,null]}]");
    CHECK(faro::parse_object("{\"v\":{\"a\":1}}", fields));
    CHECK(fields["v"] == "{\"a\":1}");
}

void test_invalid_objects()
{
    faro::Fields fields;
    CHECK(!faro::parse_object("[]", fields));
    CHECK(!faro::parse_object("{\"key\"}", fields));
    CHECK(!faro::parse_object("{\"key\":\"unterminated}", fields));
    CHECK(!faro::parse_object("{\"key\":1", fields));
    CHECK(!faro::parse_object("{\"key\":}", fields));
    CHECK(!faro::parse_object("{\"key\":\"\\q\"}", fields));
    CHECK(!faro::parse_object("{\"key\":\"a\tb\"}", fields));
    CHECK(!faro::parse_object("{\"arr\":[1,2}", fields));
    CHECK(!faro::parse_object("{\"arr\":[1,\"two]}", fields));
    CHECK(!faro::parse_object("{\"key\":1}x", fields));
    CHECK(!faro::parse_object("{\"key\":1,}", fields));
    CHECK(!faro::parse_object("{\"key\":tru}", fields));
    CHECK(!faro::parse_object("{\"key\":01}", fields));
    CHECK(!faro::parse_object("{\"arr\":[1,]}", fields));
    CHECK(!faro::parse_object("{\"emoji\":\"\\uD83D\"}", fields));
    CHECK(!faro::parse_object("{\"emoji\":\"\\uDE00\"}", fields));
    CHECK(!faro::parse_object("{\"emoji\":\"\\uD83D\\u0041\"}", fields));
    CHECK(!faro::parse_object("{\"v\":[1,,2]}", fields));
    CHECK(!faro::parse_object("{\"v\":[\"\\q\"]}", fields));
    CHECK(!faro::parse_object("{\"v\":[{\"a\":}]}", fields));
    CHECK(!faro::parse_object("{\"v\":[1 2]}", fields));
    CHECK(!faro::parse_object("{\"v\":[{\"a\":1,}]}", fields));
    CHECK(faro::parse_object("{\"key\":1,\n\"arr\":[1,2]}\n", fields));
}

}  // namespace

int main()
{
    test_round_trip_escaping();
    test_scalar_values_and_whitespace();
    test_valid_edge_cases();
    test_invalid_objects();
    if (failures != 0) {
        std::fprintf(stderr, "JSON tests: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("JSON tests: PASS");
    return 0;
}
