#include "pread_fd_registry.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

void require_cond(bool p_cond, const char *p_msg) {
	if (!p_cond) {
		std::fprintf(stderr, "FAIL: %s\n", p_msg);
		std::exit(1);
	}
}

void write_all_at(int p_fd, uint64_t p_offset, const uint8_t *p_data, size_t p_len) {
	size_t written = 0;
	while (written < p_len) {
		ssize_t n = ::pwrite64(p_fd, p_data + written, p_len - written, static_cast<off64_t>(p_offset + written));
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			require_cond(false, "pwrite64 failed on sparse test file");
		}
		written += static_cast<size_t>(n);
	}
}

void make_pattern(uint8_t p_out[16], uint8_t p_tag) {
	for (size_t i = 0; i < 16; i++) {
		p_out[i] = static_cast<uint8_t>((p_tag * 37U + i * 13U + 7U) & 0xffU);
	}
}

void test_slot_name_validation() {
	using narabox::PreadFdRegistry;

	require_cond(PreadFdRegistry::is_valid_slot_name("main.pck"), "valid main.pck");
	require_cond(PreadFdRegistry::is_valid_slot_name("main.exe"), "valid main.exe");
	require_cond(PreadFdRegistry::is_valid_slot_name("patch_01-a.pck"), "valid patch_01-a.pck");

	std::string max_len(64, 'a');
	std::string over_len(65, 'a');
	require_cond(PreadFdRegistry::is_valid_slot_name(max_len.c_str()), "valid 64-char slot");
	require_cond(!PreadFdRegistry::is_valid_slot_name(over_len.c_str()), "reject 65-char slot");

	require_cond(!PreadFdRegistry::is_valid_slot_name(nullptr), "reject null slot");
	require_cond(!PreadFdRegistry::is_valid_slot_name(""), "reject empty slot");
	require_cond(!PreadFdRegistry::is_valid_slot_name("."), "reject dot");
	require_cond(!PreadFdRegistry::is_valid_slot_name(".."), "reject dotdot");
	require_cond(!PreadFdRegistry::is_valid_slot_name(".hidden"), "reject leading dot");
	require_cond(!PreadFdRegistry::is_valid_slot_name("../main.pck"), "reject traversal");
	require_cond(!PreadFdRegistry::is_valid_slot_name("dir/main.pck"), "reject slash");
	require_cond(!PreadFdRegistry::is_valid_slot_name("dir\\main.pck"), "reject backslash");
	require_cond(!PreadFdRegistry::is_valid_slot_name("main..pck"), "reject double dot");
	require_cond(!PreadFdRegistry::is_valid_slot_name("main pck"), "reject space");
	require_cond(!PreadFdRegistry::is_valid_slot_name("main:pck"), "reject colon");
}

void test_non_seekable_and_invalid_fds(const char *p_file_path) {
	using narabox::PreadFdRegistry;

	require_cond(!PreadFdRegistry::register_fd("main.pck", -1), "reject negative fd");

	int pipefd[2] = { -1, -1 };
	require_cond(::pipe(pipefd) == 0, "create pipe");
	require_cond(!PreadFdRegistry::register_fd("pipe.pck", pipefd[0]), "reject pipe read end");
	require_cond(!PreadFdRegistry::register_fd("pipe.pck", pipefd[1]), "reject pipe write end");
	::close(pipefd[0]);
	::close(pipefd[1]);

	int wofd = ::open(p_file_path, O_WRONLY);
	require_cond(wofd >= 0, "open write-only fd");
	require_cond(!PreadFdRegistry::register_fd("wo.pck", wofd), "reject O_WRONLY fd");
	::close(wofd);
}

void test_sparse_5gib_concurrent_and_clear(const char *p_file_path) {
	using narabox::PreadFdRegistry;

	constexpr uint64_t GIB = 1024ULL * 1024ULL * 1024ULL;
	constexpr uint64_t FILE_SIZE = 5ULL * GIB + 4096ULL;

	int rw_fd = ::open(p_file_path, O_RDWR);
	require_cond(rw_fd >= 0, "open rw sparse test file");
	require_cond(::ftruncate64(rw_fd, static_cast<off64_t>(FILE_SIZE)) == 0, "ftruncate64 to 5 GiB + 4 KiB");

	const uint64_t offsets[6] = {
		0ULL,
		2ULL * GIB - 16ULL,
		2ULL * GIB + 64ULL,
		4ULL * GIB - 16ULL,
		4ULL * GIB + 64ULL,
		FILE_SIZE - 16ULL
	};
	uint8_t expected[6][16];
	for (int i = 0; i < 6; i++) {
		make_pattern(expected[i], static_cast<uint8_t>(i + 1));
		write_all_at(rw_fd, offsets[i], expected[i], 16);
	}
	::close(rw_fd);

	int ro_fd = ::open(p_file_path, O_RDONLY);
	require_cond(ro_fd >= 0, "open ro sparse test file");
	require_cond(PreadFdRegistry::register_fd("main.pck", ro_fd), "register 5 GiB sparse main.pck");
	::close(ro_fd);

	std::shared_ptr<PreadFdRegistry::FdEntry> entry = PreadFdRegistry::lookup("main.pck");
	require_cond(entry != nullptr, "lookup registered main.pck");
	require_cond(entry->length == FILE_SIZE, "verified exact 64-bit length above 4 GiB");

	uint8_t tail_buf[32];
	PreadFdRegistry::ReadStatus status = PreadFdRegistry::ReadStatus::OK;
	uint64_t n = PreadFdRegistry::read_at(entry, FILE_SIZE - 16ULL, tail_buf, 16, status);
	require_cond(n == 16 && status == PreadFdRegistry::ReadStatus::OK, "exact EOF read returns OK");
	require_cond(std::memcmp(tail_buf, expected[5], 16) == 0, "exact EOF bytes match");

	n = PreadFdRegistry::read_at(entry, FILE_SIZE - 16ULL, tail_buf, 32, status);
	require_cond(n == 16 && status == PreadFdRegistry::ReadStatus::EOF_REACHED, "read past EOF returns partial bytes and EOF");
	require_cond(std::memcmp(tail_buf, expected[5], 16) == 0, "partial EOF bytes match");

	n = PreadFdRegistry::read_at(entry, FILE_SIZE, tail_buf, 16, status);
	require_cond(n == 0 && status == PreadFdRegistry::ReadStatus::EOF_REACHED, "read at EOF returns 0 and EOF");
	entry.reset();

	constexpr int NUM_THREADS = 8;
	constexpr int ITERATIONS = 200;
	std::atomic<int> ready_count(0);
	std::atomic<bool> go_flag(false);
	std::atomic<bool> cleared_flag(false);
	std::vector<std::thread> threads;
	threads.reserve(NUM_THREADS);

	for (int t = 0; t < NUM_THREADS; t++) {
		threads.emplace_back([&, t]() {
			std::shared_ptr<PreadFdRegistry::FdEntry> reader = PreadFdRegistry::lookup("main.pck");
			require_cond(reader != nullptr, "worker lookup main.pck");
			ready_count.fetch_add(1, std::memory_order_release);
			while (!go_flag.load(std::memory_order_acquire)) {
				std::this_thread::yield();
			}
			uint8_t buf[16];
			for (int iter = 0; iter < ITERATIONS; iter++) {
				int idx = (t + iter) % 6;
				PreadFdRegistry::ReadStatus st = PreadFdRegistry::ReadStatus::IO_ERROR;
				uint64_t br = PreadFdRegistry::read_at(reader, offsets[idx], buf, 16, st);
				require_cond(br == 16 && st == PreadFdRegistry::ReadStatus::OK, "concurrent pread64 succeeded");
				require_cond(std::memcmp(buf, expected[idx], 16) == 0, "concurrent pread64 payload matched");
			}
		});
	}

	while (ready_count.load(std::memory_order_acquire) < NUM_THREADS) {
		std::this_thread::yield();
	}
	go_flag.store(true, std::memory_order_release);
	PreadFdRegistry::clear_fds();
	cleared_flag.store(true, std::memory_order_release);

	for (std::thread &th : threads) {
		th.join();
	}

	require_cond(cleared_flag.load(), "clear_fds completed");
	require_cond(PreadFdRegistry::lookup("main.pck") == nullptr, "slot cleared after active readers finished");
}

void test_slot_limits_and_replacement(const char *p_file_path) {
	using narabox::PreadFdRegistry;

	PreadFdRegistry::clear_fds();
	int ro_fd = ::open(p_file_path, O_RDONLY);
	require_cond(ro_fd >= 0, "open ro fd for slot limit test");

	for (size_t i = 0; i < PreadFdRegistry::MAX_SLOTS; i++) {
		std::string name = "slot" + std::to_string(i) + ".pck";
		require_cond(PreadFdRegistry::register_fd(name.c_str(), ro_fd), "register up to MAX_SLOTS");
	}
	require_cond(!PreadFdRegistry::register_fd("overflow.pck", ro_fd), "reject 9th distinct slot");
	require_cond(PreadFdRegistry::register_fd("slot0.pck", ro_fd), "replace existing slot when full");

	PreadFdRegistry::clear_fds();
	require_cond(PreadFdRegistry::lookup("slot0.pck") == nullptr, "slot0 cleared");
	require_cond(PreadFdRegistry::register_fd("overflow.pck", ro_fd), "register after clear_fds");

	PreadFdRegistry::clear_fds();
	::close(ro_fd);
}

}

int main() {
	char tmp_path[] = "/tmp/narabox-pread64-test-XXXXXX";
	int tmp_fd = ::mkstemp(tmp_path);
	require_cond(tmp_fd >= 0, "create temp test file");
	::close(tmp_fd);

	test_slot_name_validation();
	test_non_seekable_and_invalid_fds(tmp_path);
	test_sparse_5gib_concurrent_and_clear(tmp_path);
	test_slot_limits_and_replacement(tmp_path);

	::unlink(tmp_path);
	std::printf("PASS: pread64 registry smoke test (5 GiB sparse, 8 concurrent threads, clear_fds race safety)\n");
	return 0;
}
