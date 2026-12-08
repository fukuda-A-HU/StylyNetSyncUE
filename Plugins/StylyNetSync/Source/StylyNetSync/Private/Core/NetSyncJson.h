// NetSyncJson.h
// Part of the STYLY-NetSync Unreal Engine port. Replacement for the Newtonsoft.Json calls
// used by RPCManager.cs / MessageProcessor.cs of STYLY-NetSync (Apache-2.0):
//   JsonConvert.SerializeObject(string[])        -> EncodeJsonStringArray
//   JsonConvert.DeserializeObject<string[]>(...) -> DecodeJsonStringArray
// Also compatible with Python json.dumps / json.loads of a list of strings.
//
// Engine independent (std only), no exceptions.

#pragma once

#include <string>
#include <vector>

namespace StylyNetSync
{
namespace Core
{

// Encodes a list of UTF-8 strings as a JSON array of strings, e.g. ["a","b\"c"].
// Escapes like Newtonsoft (default handling): '"' '\\' and control characters
// (\b \f \n \r \t, others as \u00XX). Non-ASCII text is written as raw UTF-8.
// Bytes that are not valid UTF-8 are passed through unchanged.
std::string EncodeJsonStringArray(const std::vector<std::string>& Values);

// Decodes a JSON array into strings. Accepts what Newtonsoft's string[] conversion accepts:
//   * string elements (all JSON escapes incl. \uXXXX and surrogate pairs are decoded)
//   * numbers (kept as their literal text), true / false ("True" / "False"), null (empty string)
// Returns false (Out cleared) for malformed JSON, a non-array top-level value, or nested
// arrays / objects as elements. Whitespace around tokens is allowed; trailing garbage is an error.
bool DecodeJsonStringArray(const std::string& Json, std::vector<std::string>& Out);

} // namespace Core
} // namespace StylyNetSync
