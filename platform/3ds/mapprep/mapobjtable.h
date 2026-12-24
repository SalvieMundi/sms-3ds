// The map objects' table (#89): which model each kind of object in a stage's scene draws, and what
// the game's table says about it (moves, has physics, flags), read from the decompilation's
// MapObjInit.cpp. The PC tool reads that file when it runs; the game's build turns it into
// mapobj_table.inc (tools/mapprep/objtable_gen.cpp) with this same parser.
#pragma once
#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>

#include <map>
#include <string>
#include <vector>

struct ObjInfo {
	bool physical = false, move = false, hold = false;
	uint32_t flags = 0, flags2 = 0;
};

// t: MapObjInit.cpp's text. out: key (lower case) -> model name (lower case, no .bmd); objInfo: key
// (lower case) -> its entry's fields.
inline void mapObjTableParse(const std::string& t, std::map<std::string, std::string>& out, std::map<std::string, ObjInfo>& objInfo) {
	auto ident = [&](size_t& i) {
		while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r' || t[i] == '&' || t[i] == ',' || t[i] == '=' || t[i] == '{')) i++;
		const size_t b = i;
		while (i < t.size() && (isalnum((unsigned char)t[i]) || t[i] == '_')) i++;
		return t.substr(b, i - b);
	};
	auto lower = [](std::string x) {
		for (char& c : x) c = char(tolower(c));
		if (x.size() > 4 && x.compare(x.size() - 4, 4, ".bmd") == 0) x.resize(x.size() - 4);
		return x;
	};
	auto str = [&](size_t& i) {  // the next "string" from i
		const size_t a = t.find('"', i);
		if (a == std::string::npos) return std::string();
		const size_t b = t.find('"', a + 1);
		i = b + 1;
		return t.substr(a + 1, b - a - 1);
	};
	std::map<std::string, std::string> animFile, infoArr;
	for (size_t i = 0; (i = t.find("TMapObjAnimData ", i)) != std::string::npos;) {
		i += 16;
		size_t j = i;
		const std::string name = ident(j);
		if (t.compare(j, 2, "[]") != 0) continue;
		size_t k = j;
		const size_t close = t.find("};", j);
		const std::string file = str(k);
		if (k <= close && file.size() > 4) animFile[name] = lower(file);
	}
	for (size_t i = 0; (i = t.find("TMapObjAnimDataInfo ", i)) != std::string::npos;) {
		i += 20;
		size_t j = i;
		const std::string name = ident(j);
		const size_t a = t.find('{', j), b = t.find('}', j);
		if (a == std::string::npos || b < a) continue;
		std::string body = t.substr(a + 1, b - a - 1);
		const size_t c = body.rfind(',');
		size_t z = c + 1;
		std::string arr;
		while (z < body.size() && !(isalnum((unsigned char)body[z]) || body[z] == '_')) z++;
		while (z < body.size() && (isalnum((unsigned char)body[z]) || body[z] == '_')) arr += body[z++];
		infoArr[name] = arr;
	}
	for (size_t i = 0; (i = t.find("TMapObjData ", i)) != std::string::npos;) {
		i += 12;
		size_t j = i;
		ident(j);
		if (t.compare(j, 3, " = ") != 0 && t.compare(j, 2, "= ") != 0) continue;
		size_t k = j;
		const std::string key = str(k);
		str(k), str(k);  // manager, group
		const std::string info = ident(k);
		{	// the fields after the anim info: hit, collision, sound, physical, sink, hold, move, f32, flags, flags
			size_t q = k;
			const size_t close = t.find("};", q);
			std::vector<std::string> f;
			while (q < close && f.size() < 10) {
				const size_t c = t.find(',', q);
				if (c == std::string::npos || c > close) break;
				std::string x = t.substr(q, c - q);
				x.erase(0, x.find_first_not_of(" \t\r\n,"));
				f.push_back(x);
				q = c + 1;
			}
			ObjInfo oi;
			if (f.size() >= 10) {
				oi.physical = f[4] != "nullptr", oi.hold = f[6] != "nullptr", oi.move = f[7] != "nullptr";
				oi.flags = uint32_t(strtoul(f[9].c_str(), nullptr, 16));
			}
			std::string lk = key;
			for (char& ch : lk) ch = char(tolower(ch));
			objInfo[lk] = oi;
		}
		auto a = infoArr.find(info);
		if (a == infoArr.end()) continue;
		auto f2 = animFile.find(a->second);
		if (f2 != animFile.end() && !key.empty()) out.emplace(lower(key), f2->second);
	}
}
