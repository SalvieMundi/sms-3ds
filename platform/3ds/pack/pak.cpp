#include "pak.h"

#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define pack_mkdir(d) _mkdir(d)
#else
#define pack_mkdir(d) mkdir(d, 0777)
#endif

namespace pack {

bool Writer::open(const char* dir, const char* name, size_t bufBytes) {
	pack_mkdir(dir);
	path_ = std::string(dir) + "/" + name;
	tmp_ = path_ + ".tmp";
	at_ = 0;
	failed_ = false;
	f_ = fopen(tmp_.c_str(), "wb");
	if (f_ && bufBytes) setvbuf(f_, nullptr, _IOFBF, bufBytes);
	return f_ != nullptr;
}

bool Writer::write(const void* p, size_t n) {
	if (!f_ || fwrite(p, 1, n, f_) != n) {
		failed_ = true;
		return false;
	}
	at_ += uint32_t(n);
	return true;
}

bool Writer::seekStart() {
	if (!f_ || fseek(f_, 0, SEEK_SET) != 0) {
		failed_ = true;
		return false;
	}
	return true;
}

bool Writer::finish(bool keep) {
	bool ok = f_ != nullptr && !failed_;
	if (f_ && fclose(f_) != 0) ok = false;
	f_ = nullptr;
	if (!keep || !ok) {
		remove(tmp_.c_str());
		return false;
	}
	remove(path_.c_str());
	if (rename(tmp_.c_str(), path_.c_str()) != 0) {
		remove(tmp_.c_str());
		return false;
	}
	return true;
}

}  // namespace pack
