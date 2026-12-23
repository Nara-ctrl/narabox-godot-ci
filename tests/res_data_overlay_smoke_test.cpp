#include "res_data_overlay.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

void require_cond(bool p_cond, const char *p_msg) {
	if (!p_cond) {
		std::fprintf(stderr, "FAIL: %s\n", p_msg);
		std::exit(1);
	}
}

void write_small_file(const std::string &p_path, const char *p_text) {
	int fd = ::open(p_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
	require_cond(fd >= 0, "open test file for write");
	size_t len = std::strlen(p_text);
	ssize_t n = ::write(fd, p_text, len);
	::close(fd);
	require_cond(n == static_cast<ssize_t>(len), "write test file payload");
}

}

int main() {
	using narabox::ResDataOverlay;

	char root_tmpl[] = "/tmp/narabox-overlay-root-XXXXXX";
	char *root_c = ::mkdtemp(root_tmpl);
	require_cond(root_c != nullptr, "create temp overlay root");
	std::string root_dir(root_c);

	char outside_tmpl[] = "/tmp/narabox-overlay-outside-XXXXXX";
	char *outside_c = ::mkdtemp(outside_tmpl);
	require_cond(outside_c != nullptr, "create temp outside dir");
	std::string outside_dir(outside_c);
	std::string outside_file = outside_dir + "/secret.txt";
	write_small_file(outside_file, "outside");

	std::string symlink_root = outside_dir + "/root_link";
	require_cond(::symlink(root_dir.c_str(), symlink_root.c_str()) == 0, "create symlink root");

	require_cond(!ResDataOverlay::set_overlay_root(nullptr), "reject null overlay root");
	require_cond(!ResDataOverlay::set_overlay_root("relative/path"), "reject relative overlay root");
	require_cond(!ResDataOverlay::set_overlay_root("/"), "reject filesystem root");
	require_cond(!ResDataOverlay::set_overlay_root(outside_file.c_str()), "reject regular file as overlay root");
	require_cond(!ResDataOverlay::set_overlay_root(symlink_root.c_str()), "reject symlink as overlay root");
	require_cond(!ResDataOverlay::is_enabled(), "overlay remains disabled after invalid roots");

	require_cond(ResDataOverlay::set_overlay_root(root_dir.c_str()), "accept valid overlay root");
	require_cond(ResDataOverlay::is_enabled(), "overlay enabled after valid root");

	std::string fs_path;
	bool rejected = false;

	require_cond(!ResDataOverlay::resolve_confined_utf8("res://scenes/main.tscn", fs_path, false, false, rejected) && !rejected, "non-data res path returns NONE");
	require_cond(!ResDataOverlay::resolve_confined_utf8("res://data_other/file.dat", fs_path, false, false, rejected) && !rejected, "prefix collision data_other returns NONE");
	require_cond(!ResDataOverlay::resolve_confined_utf8("user://save.dat", fs_path, false, false, rejected) && !rejected, "user:// path returns NONE");

	require_cond(!ResDataOverlay::resolve_confined_utf8("res://data", fs_path, false, false, rejected) && rejected, "root res://data rejected when allow_root is false");
	require_cond(ResDataOverlay::resolve_confined_utf8("res://data", fs_path, false, true, rejected) && !rejected, "root res://data allowed when allow_root is true");
	require_cond(fs_path == root_dir + "/data", "root res://data maps to overlay/data");

	require_cond(ResDataOverlay::resolve_confined_utf8("res://data/savefile/slot1.sav", fs_path, true, false, rejected) && !rejected, "resolve nested save path with create_parents");
	require_cond(fs_path == root_dir + "/data/savefile/slot1.sav", "nested save path matches expected location");
	require_cond(ResDataOverlay::real_dir_exists_utf8(root_dir + "/data/savefile"), "parent directory created under overlay");
	write_small_file(fs_path, "save-ok");
	require_cond(ResDataOverlay::regular_file_exists_utf8(fs_path), "written overlay file detected");

	require_cond(ResDataOverlay::resolve_confined_utf8("res://DATA/DBITEM.dat", fs_path, false, false, rejected) && !rejected, "case-insensitive DATA prefix accepted");
	require_cond(fs_path == root_dir + "/data/DBITEM.dat", "case-insensitive DATA maps into overlay/data");

	const char *bad_paths[] = {
		"res://data/..",
		"res://data/../../etc/passwd",
		"res://data/savefile/../escape.txt",
		"res://data\\evil.txt",
		"res://data/sub\\evil.txt",
		"res://data/bad\nname"
	};
	for (size_t i = 0; i < sizeof(bad_paths) / sizeof(bad_paths[0]); i++) {
		require_cond(!ResDataOverlay::resolve_confined_utf8(bad_paths[i], fs_path, true, true, rejected) && rejected, "reject traversal or invalid characters");
	}

	std::string dir_symlink = root_dir + "/data/escape_dir";
	require_cond(::symlink(outside_dir.c_str(), dir_symlink.c_str()) == 0, "create escaping dir symlink");
	require_cond(!ResDataOverlay::resolve_confined_utf8("res://data/escape_dir/secret.txt", fs_path, false, false, rejected) && rejected, "reject traversal through dir symlink");
	require_cond(!ResDataOverlay::resolve_confined_utf8("res://data/escape_dir/new.txt", fs_path, true, false, rejected) && rejected, "reject write through dir symlink");

	std::string file_symlink = root_dir + "/data/savefile/link.sav";
	require_cond(::symlink(outside_file.c_str(), file_symlink.c_str()) == 0, "create escaping file symlink");
	require_cond(!ResDataOverlay::resolve_confined_utf8("res://data/savefile/link.sav", fs_path, false, false, rejected) && rejected, "reject file symlink");
	require_cond(!ResDataOverlay::regular_file_exists_utf8(file_symlink), "regular_file_exists rejects symlink");

	ResDataOverlay::clear_overlay_root();
	require_cond(!ResDataOverlay::is_enabled(), "clear_overlay_root disables overlay");

	::unlink(file_symlink.c_str());
	::unlink((root_dir + "/data/savefile/slot1.sav").c_str());
	::unlink(dir_symlink.c_str());
	::rmdir((root_dir + "/data/savefile").c_str());
	::rmdir((root_dir + "/data").c_str());
	::rmdir(root_dir.c_str());
	::unlink(symlink_root.c_str());
	::unlink(outside_file.c_str());
	::rmdir(outside_dir.c_str());

	std::printf("PASS: res://data/ overlay confinement smoke test\n");
	return 0;
}
