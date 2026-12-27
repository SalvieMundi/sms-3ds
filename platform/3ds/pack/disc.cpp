#include "disc.h"

#include <string.h>

#include <algorithm>
#include <utility>

namespace pack {

bool readAt(FILE* f, uint64_t off, void* out, size_t n) {
	// A disc offset can pass 2 GB; on Windows `long` is 32 bits, so seek with _fseeki64 there.
#ifdef _WIN32
	if (_fseeki64(f, (long long)off, SEEK_SET) != 0) return false;
#else
	if (fseek(f, (long)off, SEEK_SET) != 0) return false;
#endif
	return fread(out, 1, n, f) == n;
}

// The one file-table walk: visit(path, off, size) for each file, in table order; stops early when
// visit returns true. False only when the header or table could not be read.
template <class V>
static bool walkFst(FILE* f, V&& visit) {
	uint8_t head[0x440];
	if (!readAt(f, 0, head, sizeof head)) return false;
	const uint32_t fstOff = be32(head + 0x424), fstSize = be32(head + 0x428);
	if (!fstSize || fstSize > (64u << 20)) return false;
	std::vector<uint8_t> fst(fstSize);
	if (!readAt(f, fstOff, fst.data(), fstSize)) return false;
	const uint32_t n = be32(&fst[8]);
	if (size_t(n) * 12 > fstSize) return false;
	const size_t strtab = size_t(n) * 12;
	std::vector<std::pair<uint32_t, std::string>> stack{{n, ""}};
	for (uint32_t i = 1; i < n; i++) {
		while (stack.size() > 1 && i >= stack.back().first) stack.pop_back();
		const size_t no = strtab + (be32(&fst[i * 12]) & 0xFFFFFF);
		if (no >= fstSize) return false;
		const std::string path = stack.back().second + "/" + reinterpret_cast<const char*>(&fst[no]);
		const uint32_t a = be32(&fst[i * 12 + 4]), b = be32(&fst[i * 12 + 8]);
		if (fst[i * 12]) stack.push_back({b, path});
		else if (visit(path, a, b)) return true;
	}
	return true;
}

bool discFiles(FILE* f, std::vector<DiscFile>& out) {
	return walkFst(f, [&](const std::string& path, uint32_t a, uint32_t b) {
		out.push_back(DiscFile{path, a, b});
		return false;
	});
}

bool discLocate(const char* iso, const std::string& want, uint32_t& off, uint32_t& size) {
	FILE* f = fopen(iso, "rb");
	if (!f) return false;
	bool found = false;
	walkFst(f, [&](const std::string& path, uint32_t a, uint32_t b) {
		if (path != want) return false;
		off = a, size = b, found = true;
		return true;
	});
	fclose(f);
	return found;
}

bool discRead(const char* iso, const std::string& want, std::vector<uint8_t>& out) {
	FILE* f = fopen(iso, "rb");
	if (!f) return false;
	bool ok = false;
	walkFst(f, [&](const std::string& path, uint32_t a, uint32_t b) {
		if (path != want) return false;
		out.resize(b);
		ok = readAt(f, a, out.data(), b);
		return true;
	});
	fclose(f);
	return ok;
}

bool yaz0(const uint8_t* d, size_t n, std::vector<uint8_t>& out) {
	if (n < 16 || memcmp(d, "Yaz0", 4) != 0) return false;
	const uint32_t size = be32(d + 4);
	out.assign(size, 0);
	size_t src = 16, dst = 0;
	while (dst < size && src < n) {
		const uint8_t code = d[src++];
		for (int bit = 7; bit >= 0 && dst < size && src < n; bit--) {
			if (code & (1 << bit)) {
				out[dst++] = d[src++];
			} else {
				if (src + 1 >= n) return false;
				const uint8_t b1 = d[src], b2 = d[src + 1];
				src += 2;
				const size_t back = ((b1 & 0xF) << 8 | b2) + 1;
				uint32_t len = b1 >> 4;
				if (len == 0) {
					if (src >= n) return false;
					len = d[src++] + 0x12;
				} else {
					len += 2;
				}
				if (back > dst) return false;
				for (uint32_t k = 0; k < len && dst < size; k++, dst++) out[dst] = out[dst - back];
			}
		}
	}
	return dst == size;
}

bool yaz0OrCopy(const std::vector<uint8_t>& d, std::vector<uint8_t>& out) {
	if (d.size() < 16 || memcmp(d.data(), "Yaz0", 4) != 0) {
		out = d;
		return true;
	}
	return yaz0(d.data(), d.size(), out);
}

bool yaz0Run(const uint8_t* d, size_t avail, bool last, uint8_t* out, Yaz0Pos& z, size_t until) {
	until = std::min(until, z.size);
	while (z.out < until) {
		if (z.bit == 8) {
			if (z.in >= avail) break;
			z.code = d[z.in++], z.bit = 0;
		}
		if (z.code & (0x80 >> z.bit)) {
			if (z.in >= avail) break;
			out[z.out++] = d[z.in++];
		} else {
			if (z.in + 2 > avail) break;
			const uint8_t b1 = d[z.in], b2 = d[z.in + 1];
			if (!(b1 >> 4) && z.in + 3 > avail) break;
			z.in += 2;
			const size_t dist = (size_t(b1 & 0xF) << 8 | b2) + 1;
			size_t len = b1 >> 4;
			len = len ? len + 2 : size_t(d[z.in++]) + 0x12;
			if (dist > z.out) return false;
			len = std::min(len, z.size - z.out);
			for (size_t k = 0; k < len; k++, z.out++) out[z.out] = out[z.out - dist];
		}
		z.bit++;
	}
	return !last || z.out >= until || z.in < avail;
}

}  // namespace pack
