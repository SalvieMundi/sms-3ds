// The game's build: the decompilation's MapObjInit.cpp turned into mapobj_table.inc, the map objects'
// table platform/3ds/mapprep reads (built in, as the console has no decompilation to read).
//   objtable_gen <MapObjInit.cpp> <mapobj_table.inc>
#include <stdio.h>

#include "../../platform/3ds/mapprep/mapobjtable.h"

int main(int argc, char** argv) {
	if (argc != 3) return 2;
	FILE* f = fopen(argv[1], "rb");
	if (!f) return 1;
	std::string t;
	char buf[65536];
	for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) t.append(buf, n);
	fclose(f);
	std::map<std::string, std::string> models;
	std::map<std::string, ObjInfo> info;
	mapObjTableParse(t, models, info);
	if (models.empty()) return 1;
	FILE* o = fopen(argv[2], "w");
	if (!o) return 1;
	fprintf(o, "// made by tools/mapprep/objtable_gen.cpp from MapObjInit.cpp: key, model, physical, move, hold, flags\n");
	std::map<std::string, bool> keys;
	for (auto& [k, v] : models) keys[k] = true;
	for (auto& [k, v] : info) keys[k] = true;
	for (auto& [k, unused] : keys) {
		auto m = models.find(k);
		auto i = info.find(k);
		const ObjInfo oi = i != info.end() ? i->second : ObjInfo{};
		fprintf(o, "{\"%s\", \"%s\", %d, %d, %d, 0x%xu},\n", k.c_str(), m != models.end() ? m->second.c_str() : "", oi.physical, oi.move,
		        oi.hold, oi.flags);
	}
	return fclose(o) == 0 ? 0 : 1;
}
