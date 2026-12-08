// json_unit_test.cpp
// Unit test of NetSyncJson (the Newtonsoft.Json replacement used for RPC arguments).

#include "NetSyncJson.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace StylyNetSync::Core;

namespace
{
int Failures = 0;

void Expect(bool bCondition, const char* Text, int Line)
{
	if (!bCondition)
	{
		std::printf("FAIL line %d: %s\n", Line, Text);
		++Failures;
	}
}
#define EXPECT(cond) Expect((cond), #cond, __LINE__)

bool RoundTrips(const std::vector<std::string>& Values)
{
	std::vector<std::string> Back;
	return DecodeJsonStringArray(EncodeJsonStringArray(Values), Back) && Back == Values;
}
} // namespace

int main()
{
	// Encoding matches Newtonsoft default escaping.
	EXPECT(EncodeJsonStringArray({}) == "[]");
	EXPECT(EncodeJsonStringArray({""}) == "[\"\"]");
	EXPECT(EncodeJsonStringArray({"a", "b"}) == "[\"a\",\"b\"]");
	EXPECT(EncodeJsonStringArray({"say \"hi\""}) == "[\"say \\\"hi\\\"\"]");
	EXPECT(EncodeJsonStringArray({"back\\slash"}) == "[\"back\\\\slash\"]");
	EXPECT(EncodeJsonStringArray({"l1\nl2\r\t"}) == "[\"l1\\nl2\\r\\t\"]");
	EXPECT(EncodeJsonStringArray({std::string("\x01\x1f", 2)}) == "[\"\\u0001\\u001f\"]");
	EXPECT(EncodeJsonStringArray({"\xE3\x81\x82"}) == "[\"\xE3\x81\x82\"]"); // raw UTF-8 like Newtonsoft

	// Round trips.
	EXPECT(RoundTrips({}));
	EXPECT(RoundTrips({""}));
	EXPECT(RoundTrips({"", "", ""}));
	EXPECT(RoundTrips({"\xE3\x81\x93\xE3\x82\x93\xE3\x81\xAB\xE3\x81\xA1\xE3\x81\xAF", "say \"hi\"", "back\\slash", "line1\nline2", "tab\tx", "\xF0\x9F\x98\x80"}));
	EXPECT(RoundTrips({std::string("\x01\x02\x7f", 3), "\"\\\"", "/"}));

	// Decoding of what Python json.dumps (ensure_ascii) produces.
	std::vector<std::string> Out;
	EXPECT(DecodeJsonStringArray("[\"\\u3053\\u3093\\u306b\\u3061\\u306f\", \"\\ud83d\\ude00\", \"a\\/b\"]", Out));
	EXPECT(Out.size() == 3 && Out[0] == "\xE3\x81\x93\xE3\x82\x93\xE3\x81\xAB\xE3\x81\xA1\xE3\x81\xAF" && Out[1] == "\xF0\x9F\x98\x80" && Out[2] == "a/b");
	EXPECT(DecodeJsonStringArray("  [ ]  ", Out) && Out.empty());
	EXPECT(DecodeJsonStringArray("[1, 2.5, -3e2, true, false, null, \"x\"]", Out));
	EXPECT(Out.size() == 7 && Out[0] == "1" && Out[1] == "2.5" && Out[2] == "-3e2" && Out[3] == "True" && Out[4] == "False" &&
		Out[5].empty() && Out[6] == "x");
	EXPECT(DecodeJsonStringArray("[\"\\ud83d\"]", Out) && Out.size() == 1 && Out[0] == "\xEF\xBF\xBD"); // lone surrogate

	// Malformed input is rejected and leaves Out empty.
	EXPECT(!DecodeJsonStringArray("", Out) && Out.empty());
	EXPECT(!DecodeJsonStringArray("{}", Out));
	EXPECT(!DecodeJsonStringArray("[\"a\"", Out));
	EXPECT(!DecodeJsonStringArray("[\"a\",]", Out));
	EXPECT(!DecodeJsonStringArray("[[\"a\"]]", Out));
	EXPECT(!DecodeJsonStringArray("[{\"a\":1}]", Out));
	EXPECT(!DecodeJsonStringArray("[\"a\"] x", Out));
	EXPECT(!DecodeJsonStringArray("[\"\\q\"]", Out));
	EXPECT(!DecodeJsonStringArray("[\"\\u12\"]", Out));
	EXPECT(!DecodeJsonStringArray("[\"a\nb\"]", Out)); // raw control character
	EXPECT(!DecodeJsonStringArray("[01x]", Out));

	if (Failures == 0)
	{
		std::printf("JSON UNIT TESTS PASSED\n");
		return 0;
	}
	std::printf("%d failures\n", Failures);
	return 1;
}
