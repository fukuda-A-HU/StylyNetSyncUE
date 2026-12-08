// NetSyncJson.cpp
// Part of the STYLY-NetSync Unreal Engine port (JSON string-array codec replacing the
// Newtonsoft.Json usage in RPCManager.cs / MessageProcessor.cs of STYLY-NetSync, Apache-2.0).

#include "NetSyncJson.h"

#include <cstddef>
#include <cstdint>

namespace StylyNetSync
{
namespace Core
{
namespace
{

void JsonAppendUtf8(std::string& Out, uint32_t CodePoint)
{
	if (CodePoint < 0x80u)
	{
		Out.push_back(static_cast<char>(CodePoint));
	}
	else if (CodePoint < 0x800u)
	{
		Out.push_back(static_cast<char>(0xC0u | (CodePoint >> 6)));
		Out.push_back(static_cast<char>(0x80u | (CodePoint & 0x3Fu)));
	}
	else if (CodePoint < 0x10000u)
	{
		Out.push_back(static_cast<char>(0xE0u | (CodePoint >> 12)));
		Out.push_back(static_cast<char>(0x80u | ((CodePoint >> 6) & 0x3Fu)));
		Out.push_back(static_cast<char>(0x80u | (CodePoint & 0x3Fu)));
	}
	else
	{
		Out.push_back(static_cast<char>(0xF0u | (CodePoint >> 18)));
		Out.push_back(static_cast<char>(0x80u | ((CodePoint >> 12) & 0x3Fu)));
		Out.push_back(static_cast<char>(0x80u | ((CodePoint >> 6) & 0x3Fu)));
		Out.push_back(static_cast<char>(0x80u | (CodePoint & 0x3Fu)));
	}
}

class JsonCursor
{
public:
	explicit JsonCursor(const std::string& InText) : Text(InText) {}

	bool AtEnd() const { return Pos >= Text.size(); }
	char Peek() const { return Text[Pos]; }

	void SkipWhitespace()
	{
		while (Pos < Text.size())
		{
			const char C = Text[Pos];
			if (C == ' ' || C == '\t' || C == '\n' || C == '\r')
			{
				++Pos;
			}
			else
			{
				break;
			}
		}
	}

	bool Consume(char Expected)
	{
		if (Pos < Text.size() && Text[Pos] == Expected)
		{
			++Pos;
			return true;
		}
		return false;
	}

	bool ConsumeLiteral(const char* Literal)
	{
		size_t Length = 0;
		while (Literal[Length] != '\0')
		{
			++Length;
		}
		if (Pos + Length > Text.size())
		{
			return false;
		}
		for (size_t Index = 0; Index < Length; ++Index)
		{
			if (Text[Pos + Index] != Literal[Index])
			{
				return false;
			}
		}
		Pos += Length;
		return true;
	}

	bool ParseHex4(uint32_t& OutValue)
	{
		if (Pos + 4 > Text.size())
		{
			return false;
		}
		uint32_t Value = 0;
		for (size_t Index = 0; Index < 4; ++Index)
		{
			const char C = Text[Pos + Index];
			uint32_t Digit = 0;
			if (C >= '0' && C <= '9')
			{
				Digit = static_cast<uint32_t>(C - '0');
			}
			else if (C >= 'a' && C <= 'f')
			{
				Digit = static_cast<uint32_t>(C - 'a') + 10u;
			}
			else if (C >= 'A' && C <= 'F')
			{
				Digit = static_cast<uint32_t>(C - 'A') + 10u;
			}
			else
			{
				return false;
			}
			Value = (Value << 4) | Digit;
		}
		Pos += 4;
		OutValue = Value;
		return true;
	}

	// Parses a string token; the opening quote has not been consumed yet.
	bool ParseString(std::string& Out)
	{
		if (!Consume('"'))
		{
			return false;
		}
		while (Pos < Text.size())
		{
			const char C = Text[Pos++];
			if (C == '"')
			{
				return true;
			}
			if (static_cast<unsigned char>(C) < 0x20u)
			{
				return false; // Raw control characters are not allowed in JSON strings.
			}
			if (C != '\\')
			{
				Out.push_back(C);
				continue;
			}
			if (Pos >= Text.size())
			{
				return false;
			}
			const char Esc = Text[Pos++];
			switch (Esc)
			{
			case '"': Out.push_back('"'); break;
			case '\\': Out.push_back('\\'); break;
			case '/': Out.push_back('/'); break;
			case 'b': Out.push_back('\b'); break;
			case 'f': Out.push_back('\f'); break;
			case 'n': Out.push_back('\n'); break;
			case 'r': Out.push_back('\r'); break;
			case 't': Out.push_back('\t'); break;
			case 'u':
			{
				uint32_t Unit = 0;
				if (!ParseHex4(Unit))
				{
					return false;
				}
				if (Unit >= 0xD800u && Unit <= 0xDBFFu)
				{
					// High surrogate: combine with a following \uDC00..\uDFFF when present.
					uint32_t Low = 0;
					const size_t Saved = Pos;
					if (Consume('\\') && Consume('u') && ParseHex4(Low) && Low >= 0xDC00u && Low <= 0xDFFFu)
					{
						JsonAppendUtf8(Out, 0x10000u + ((Unit - 0xD800u) << 10) + (Low - 0xDC00u));
					}
					else
					{
						Pos = Saved;
						JsonAppendUtf8(Out, 0xFFFDu); // Lone surrogate cannot be represented in UTF-8.
					}
				}
				else if (Unit >= 0xDC00u && Unit <= 0xDFFFu)
				{
					JsonAppendUtf8(Out, 0xFFFDu);
				}
				else
				{
					JsonAppendUtf8(Out, Unit);
				}
				break;
			}
			default:
				return false;
			}
		}
		return false; // Unterminated string.
	}

	// Parses a number token and returns its literal text.
	bool ParseNumber(std::string& Out)
	{
		const size_t Start = Pos;
		if (Pos < Text.size() && Text[Pos] == '-')
		{
			++Pos;
		}
		size_t IntDigits = 0;
		while (Pos < Text.size() && Text[Pos] >= '0' && Text[Pos] <= '9')
		{
			++Pos;
			++IntDigits;
		}
		if (IntDigits == 0)
		{
			return false;
		}
		if (Pos < Text.size() && Text[Pos] == '.')
		{
			++Pos;
			size_t FracDigits = 0;
			while (Pos < Text.size() && Text[Pos] >= '0' && Text[Pos] <= '9')
			{
				++Pos;
				++FracDigits;
			}
			if (FracDigits == 0)
			{
				return false;
			}
		}
		if (Pos < Text.size() && (Text[Pos] == 'e' || Text[Pos] == 'E'))
		{
			++Pos;
			if (Pos < Text.size() && (Text[Pos] == '+' || Text[Pos] == '-'))
			{
				++Pos;
			}
			size_t ExpDigits = 0;
			while (Pos < Text.size() && Text[Pos] >= '0' && Text[Pos] <= '9')
			{
				++Pos;
				++ExpDigits;
			}
			if (ExpDigits == 0)
			{
				return false;
			}
		}
		Out.assign(Text, Start, Pos - Start);
		return true;
	}

private:
	const std::string& Text;
	size_t Pos = 0;
};

} // namespace

std::string EncodeJsonStringArray(const std::vector<std::string>& Values)
{
	static const char HexDigits[] = "0123456789abcdef";
	std::string Out;
	Out.push_back('[');
	for (size_t Index = 0; Index < Values.size(); ++Index)
	{
		if (Index > 0)
		{
			Out.push_back(',');
		}
		Out.push_back('"');
		for (const char C : Values[Index])
		{
			const unsigned char U = static_cast<unsigned char>(C);
			switch (C)
			{
			case '"': Out += "\\\""; break;
			case '\\': Out += "\\\\"; break;
			case '\b': Out += "\\b"; break;
			case '\f': Out += "\\f"; break;
			case '\n': Out += "\\n"; break;
			case '\r': Out += "\\r"; break;
			case '\t': Out += "\\t"; break;
			default:
				if (U < 0x20u)
				{
					Out += "\\u00";
					Out.push_back(HexDigits[(U >> 4) & 0xFu]);
					Out.push_back(HexDigits[U & 0xFu]);
				}
				else
				{
					Out.push_back(C);
				}
				break;
			}
		}
		Out.push_back('"');
	}
	Out.push_back(']');
	return Out;
}

bool DecodeJsonStringArray(const std::string& Json, std::vector<std::string>& Out)
{
	Out.clear();
	JsonCursor Cursor(Json);
	Cursor.SkipWhitespace();
	if (!Cursor.Consume('['))
	{
		return false;
	}
	std::vector<std::string> Result;
	Cursor.SkipWhitespace();
	if (Cursor.Consume(']'))
	{
		Cursor.SkipWhitespace();
		return Cursor.AtEnd();
	}
	for (;;)
	{
		Cursor.SkipWhitespace();
		if (Cursor.AtEnd())
		{
			return false;
		}
		std::string Element;
		const char C = Cursor.Peek();
		if (C == '"')
		{
			if (!Cursor.ParseString(Element))
			{
				return false;
			}
		}
		else if (C == '-' || (C >= '0' && C <= '9'))
		{
			if (!Cursor.ParseNumber(Element))
			{
				return false;
			}
		}
		else if (C == 't')
		{
			if (!Cursor.ConsumeLiteral("true"))
			{
				return false;
			}
			Element = "True";
		}
		else if (C == 'f')
		{
			if (!Cursor.ConsumeLiteral("false"))
			{
				return false;
			}
			Element = "False";
		}
		else if (C == 'n')
		{
			if (!Cursor.ConsumeLiteral("null"))
			{
				return false;
			}
			// Newtonsoft yields a null string; std::string cannot be null, use empty.
		}
		else
		{
			return false; // Nested array / object / garbage.
		}
		Result.push_back(std::move(Element));
		Cursor.SkipWhitespace();
		if (Cursor.Consume(','))
		{
			continue;
		}
		if (Cursor.Consume(']'))
		{
			break;
		}
		return false;
	}
	Cursor.SkipWhitespace();
	if (!Cursor.AtEnd())
	{
		return false;
	}
	Out = std::move(Result);
	return true;
}

} // namespace Core
} // namespace StylyNetSync
