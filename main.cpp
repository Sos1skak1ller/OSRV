#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>
#include <memory>

#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <pthread.h>

// Portable barrier implementation for platforms without pthread_barrier_t (e.g., macOS)
struct PortableBarrier {
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	unsigned threshold;
	unsigned count;
	unsigned generation;
};

static int barrier_init(PortableBarrier* b, unsigned count) {
	if (count == 0) return EINVAL;
	int rc = 0;
	if ((rc = pthread_mutex_init(&b->mutex, nullptr)) != 0) return rc;
	if ((rc = pthread_cond_init(&b->cond, nullptr)) != 0) {
		pthread_mutex_destroy(&b->mutex);
		return rc;
	}
	b->threshold = count;
	b->count = 0;
	b->generation = 0;
	return 0;
}

static int barrier_destroy(PortableBarrier* b) {
	int rc1 = pthread_mutex_destroy(&b->mutex);
	int rc2 = pthread_cond_destroy(&b->cond);
	return rc1 != 0 ? rc1 : rc2;
}

static int barrier_wait(PortableBarrier* b) {
	pthread_mutex_lock(&b->mutex);
	unsigned gen = b->generation;
	if (++b->count == b->threshold) {
		b->generation++;
		b->count = 0;
		pthread_cond_broadcast(&b->cond);
		pthread_mutex_unlock(&b->mutex);
		return 0;
	}
	while (gen == b->generation) {
		pthread_cond_wait(&b->cond, &b->mutex);
	}
	pthread_mutex_unlock(&b->mutex);
	return 0;
}

struct ProgramOptions {
	std::string inputPath;
	std::string outputPath;
	uint64_t x0 = 1;   // seed
	uint64_t a = 1103515245ULL; // multiplier (default typical LCG)
	uint64_t c = 12345ULL;      // increment
	uint64_t m = (1ULL << 31);  // modulus
};

static void print_usage(const char* prog) {
	std::fprintf(stderr,
		"Usage: %s -i <input> -o <output> -x <seed> -a <multiplier> -c <increment> -m <modulus>\n",
		prog);
}

static bool parse_cli(int argc, char** argv, ProgramOptions& opts) {
	int opt;
	while ((opt = ::getopt(argc, argv, "i:o:x:a:c:m:h")) != -1) {
		switch (opt) {
			case 'i': opts.inputPath = optarg; break;
			case 'o': opts.outputPath = optarg; break;
			case 'x': opts.x0 = std::strtoull(optarg, nullptr, 10); break;
			case 'a': opts.a = std::strtoull(optarg, nullptr, 10); break;
			case 'c': opts.c = std::strtoull(optarg, nullptr, 10); break;
			case 'm': opts.m = std::strtoull(optarg, nullptr, 10); break;
			case 'h': print_usage(argv[0]); return false;
			default: print_usage(argv[0]); return false;
		}
	}
	if (opts.inputPath.empty() || opts.outputPath.empty()) {
		print_usage(argv[0]);
		return false;
	}
	if (opts.m == 0) {
		std::fprintf(stderr, "Modulus m must be > 0\n");
		return false;
	}
	return true;
}

struct Timing {
	struct timespec start{};
	struct timespec end{};
};

static void ts_now(struct timespec& ts) {
	clock_gettime(CLOCK_MONOTONIC, &ts);
}

static double ts_elapsed_ms(const struct timespec& a, const struct timespec& b) {
	const double sec = static_cast<double>(b.tv_sec - a.tv_sec);
	const double nsec = static_cast<double>(b.tv_nsec - a.tv_nsec);
	return sec * 1000.0 + nsec / 1e6;
}

struct LCGParams {
	uint64_t x0;
	uint64_t a;
	uint64_t c;
	uint64_t m;
};

struct LCGTask {
	LCGParams params;
	uint8_t* buffer; // output keystream bytes
	size_t length;   // number of bytes to fill
};

static uint64_t lcg_next(uint64_t x, const LCGParams& p) {
	// x_{n+1} = (a * x_n + c) mod m
	// Use builtin 128-bit to avoid overflow before mod if available
	__uint128_t prod = static_cast<__uint128_t>(p.a) * static_cast<__uint128_t>(x);
	uint64_t val = static_cast<uint64_t>((prod + p.c) % p.m);
	return val;
}

static void* lcg_thread_fn(void* arg) {
	LCGTask* task = static_cast<LCGTask*>(arg);
	uint64_t x = task->params.x0 % task->params.m;
	uint8_t* out = task->buffer;
	const size_t n = task->length;
	// Generate as bytes by taking low 8 bits of each LCG state
	for (size_t i = 0; i < n; ++i) {
		x = lcg_next(x, task->params);
		out[i] = static_cast<uint8_t>(x & 0xFFu);
	}
	return nullptr;
}

struct WorkerContext {
	const uint8_t* input;
	const uint8_t* keystream;
	uint8_t* output;
	size_t offset;
	size_t length;
	PortableBarrier* barrier;
};

static void* worker_fn(void* arg) {
	WorkerContext* ctx = static_cast<WorkerContext*>(arg);
	const uint8_t* in = ctx->input + ctx->offset;
	const uint8_t* key = ctx->keystream + ctx->offset;
	uint8_t* out = ctx->output + ctx->offset;
	for (size_t i = 0; i < ctx->length; ++i) {
		out[i] = in[i] ^ key[i];
	}
	// wait on barrier
	barrier_wait(ctx->barrier);
	return nullptr;
}

int main(int argc, char** argv) {
	ProgramOptions opts;
	if (!parse_cli(argc, argv, opts)) {
		return EXIT_FAILURE;
	}

	// Timing buckets
	Timing t_map{}; Timing t_lcg{}; Timing t_xor{}; Timing t_write{};

	// Open input
	ts_now(t_map.start);
	int fd_in = ::open(opts.inputPath.c_str(), O_RDONLY);
	if (fd_in < 0) {
		std::perror("open input");
		return EXIT_FAILURE;
	}
	struct stat st{};
	if (fstat(fd_in, &st) != 0) {
		std::perror("fstat");
		::close(fd_in);
		return EXIT_FAILURE;
	}
	if (!S_ISREG(st.st_mode)) {
		std::fprintf(stderr, "Input is not a regular file\n");
		::close(fd_in);
		return EXIT_FAILURE;
	}
	const size_t file_size = static_cast<size_t>(st.st_size);
	const size_t MAX_FILE_SIZE = static_cast<size_t>(1ull << 32); // 4 GiB limit
	if (file_size == 0 || file_size > MAX_FILE_SIZE) {
		std::fprintf(stderr, "Unsupported file size: %zu bytes (limit %zu)\n", file_size, MAX_FILE_SIZE);
		::close(fd_in);
		return EXIT_FAILURE;
	}
	void* map_in = mmap(nullptr, file_size, PROT_READ, MAP_PRIVATE, fd_in, 0);
	if (map_in == MAP_FAILED) {
		std::perror("mmap input");
		::close(fd_in);
		return EXIT_FAILURE;
	}
	const uint8_t* input_bytes = static_cast<const uint8_t*>(map_in);
	ts_now(t_map.end);

	// Prepare keystream buffer
	std::unique_ptr<uint8_t[]> keystream(new (std::nothrow) uint8_t[file_size]);
	if (!keystream) {
		std::fprintf(stderr, "Allocation failed for keystream\n");
		munmap(map_in, file_size);
		::close(fd_in);
		return EXIT_FAILURE;
	}

	// Launch LCG thread
	LCGTask ltask{LCGParams{opts.x0, opts.a, opts.c, opts.m}, keystream.get(), file_size};
	pthread_t lcg_thread;
	ts_now(t_lcg.start);
	if (pthread_create(&lcg_thread, nullptr, lcg_thread_fn, &ltask) != 0) {
		std::perror("pthread_create lcg");
		munmap(map_in, file_size);
		::close(fd_in);
		return EXIT_FAILURE;
	}
	if (pthread_join(lcg_thread, nullptr) != 0) {
		std::perror("pthread_join lcg");
		munmap(map_in, file_size);
		::close(fd_in);
		return EXIT_FAILURE;
	}
	ts_now(t_lcg.end);

	// Output buffer
	std::unique_ptr<uint8_t[]> output(new (std::nothrow) uint8_t[file_size]);
	if (!output) {
		std::fprintf(stderr, "Allocation failed for output\n");
		munmap(map_in, file_size);
		::close(fd_in);
		return EXIT_FAILURE;
	}

	// Determine worker count = CPU cores
	long cpu_count = sysconf(_SC_NPROCESSORS_ONLN);
	if (cpu_count <= 0) cpu_count = 1;
	const size_t num_workers = static_cast<size_t>(cpu_count);

	// Create barrier for N workers + main
	PortableBarrier barrier;
	if (barrier_init(&barrier, static_cast<unsigned>(num_workers + 1)) != 0) {
		std::perror("barrier_init");
		munmap(map_in, file_size);
		::close(fd_in);
		return EXIT_FAILURE;
	}

	// Spawn workers
	std::vector<pthread_t> workers(num_workers);
	std::vector<WorkerContext> contexts(num_workers);

	const size_t base = file_size / num_workers;
	const size_t rem = file_size % num_workers;

	ts_now(t_xor.start);
	for (size_t i = 0, off = 0; i < num_workers; ++i) {
		size_t chunk = base + (i < rem ? 1 : 0);
		contexts[i] = WorkerContext{input_bytes, keystream.get(), output.get(), off, chunk, &barrier};
		if (pthread_create(&workers[i], nullptr, worker_fn, &contexts[i]) != 0) {
			std::perror("pthread_create worker");
			// Best effort cancel others not started; join started
			for (size_t j = 0; j < i; ++j) pthread_cancel(workers[j]);
			for (size_t j = 0; j < i; ++j) pthread_join(workers[j], nullptr);
			barrier_destroy(&barrier);
			munmap(map_in, file_size);
			::close(fd_in);
			return EXIT_FAILURE;
		}
		off += chunk;
	}

	// Main waits on barrier; will unblock when all workers arrived
	barrier_wait(&barrier);
	ts_now(t_xor.end);

	// Join workers
	for (size_t i = 0; i < num_workers; ++i) {
		pthread_join(workers[i], nullptr);
	}

	// Write output
	ts_now(t_write.start);
	int fd_out = ::open(opts.outputPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd_out < 0) {
		std::perror("open output");
		barrier_destroy(&barrier);
		munmap(map_in, file_size);
		::close(fd_in);
		return EXIT_FAILURE;
	}
	ssize_t total = 0;
	while (static_cast<size_t>(total) < file_size) {
		ssize_t written = ::write(fd_out, output.get() + total, file_size - static_cast<size_t>(total));
		if (written < 0) {
			if (errno == EINTR) continue;
			std::perror("write");
			::close(fd_out);
			barrier_destroy(&barrier);
			munmap(map_in, file_size);
			::close(fd_in);
			return EXIT_FAILURE;
		}
		total += written;
	}
	::close(fd_out);
	ts_now(t_write.end);

	// Cleanup
	barrier_destroy(&barrier);
	munmap(map_in, file_size);
	::close(fd_in);

	// Report timings
	double map_ms = ts_elapsed_ms(t_map.start, t_map.end);
	double lcg_ms = ts_elapsed_ms(t_lcg.start, t_lcg.end);
	double xor_ms = ts_elapsed_ms(t_xor.start, t_xor.end);
	double write_ms = ts_elapsed_ms(t_write.start, t_write.end);
	std::fprintf(stderr,
		"Timing: map=%.3f ms, lcg=%.3f ms, xor=%.3f ms, write=%.3f ms\n",
		map_ms, lcg_ms, xor_ms, write_ms);

	return EXIT_SUCCESS;
}


