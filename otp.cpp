#include <iostream>
#include <fstream>
#include <vector>
#include <thread>
#include <pthread.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <cstring>
#include <sys/sysctl.h>
#include <chrono>

struct LCGParams {
    uint32_t x0, a, c, m;
};


struct SimpleBarrier {
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
    int count = 0;
    int total = 0;
    void init(int n) { total = n; count = 0; }
    void wait() {
        pthread_mutex_lock(&mutex);
        count++;
        if (count == total) {
            count = 0;
            pthread_cond_broadcast(&cond);
        } else {
            while (count != 0)
                pthread_cond_wait(&cond, &mutex);
        }
        pthread_mutex_unlock(&mutex);
    }
};

struct WorkerContext {
    SimpleBarrier* barrier;
    const uint8_t* text;
    const uint8_t* pad;
    uint8_t* output;
    size_t start, end;
};

void* lcg_thread_func(void* arg) {
    auto* params = static_cast<std::pair<LCGParams, std::vector<uint8_t>*>*>(arg);
    auto [lcg, pad] = *params;
    uint32_t x = lcg.x0;
    for (size_t i = 0; i < pad->size(); ++i) {
        x = (lcg.a * x + lcg.c) % lcg.m;
        (*pad)[i] = x & 0xFF;
    }
    return nullptr;
}

void* worker_func(void* arg) {
    auto* ctx = static_cast<WorkerContext*>(arg);
    for (size_t i = ctx->start; i < ctx->end; ++i)
        ctx->output[i] = ctx->text[i] ^ ctx->pad[i];
    ctx->barrier->wait();
    return nullptr;
}

int get_cpu_cores() {
#ifdef __APPLE__
    int nm[2] = {CTL_HW, HW_AVAILCPU};
    int count;
    size_t len = sizeof(count);
    sysctl(nm, 2, &count, &len, NULL, 0);
    if(count < 1) {
        nm[1] = HW_NCPU;
        sysctl(nm, 2, &count, &len, NULL, 0);
        if(count < 1) count = 1;
    }
    return count;
#else
    return sysconf(_SC_NPROCESSORS_ONLN);
#endif
}


int main(int argc, char* argv[]) {
    using clock = std::chrono::high_resolution_clock;
    auto t_start = clock::now();

    char *infile = nullptr, *outfile = nullptr;
    LCGParams lcg{};
    int opt;
    while ((opt = getopt(argc, argv, "i:o:x:a:c:m:")) != -1) {
        switch (opt) {
            case 'i': infile = optarg; break;
            case 'o': outfile = optarg; break;
            case 'x': lcg.x0 = std::stoul(optarg); break;
            case 'a': lcg.a  = std::stoul(optarg); break;
            case 'c': lcg.c  = std::stoul(optarg); break;
            case 'm': lcg.m  = std::stoul(optarg); break;
            default:
                std::cerr << "Usage: otp -i input -o output -x x0 -a a -c c -m m\n";
                return 1;
        }
    }
    if (!infile || !outfile) {
        std::cerr << "Input/output file not specified\n";
        return 1;
    }

    auto t_file_start = clock::now();

    int fd = open(infile, O_RDONLY);
    if (fd < 0) { perror("open"); return 1; }
    struct stat st;
    if (fstat(fd, &st) < 0) { perror("fstat"); return 1; }
    size_t filesize = st.st_size;
    if (filesize == 0) { std::cerr << "Empty file\n"; return 1; }
    uint8_t* text = (uint8_t*)mmap(nullptr, filesize, PROT_READ, MAP_PRIVATE, fd, 0);
    if (text == MAP_FAILED) { perror("mmap"); return 1; }
    close(fd);

    auto t_file_end = clock::now();
    auto t_lcg_start = clock::now();

    std::vector<uint8_t> pad(filesize);
    auto lcg_args = std::make_pair(lcg, &pad);
    pthread_t lcg_thread;
    pthread_create(&lcg_thread, nullptr, lcg_thread_func, &lcg_args);
    pthread_join(lcg_thread, nullptr);
    
    
    auto t_lcg_end = clock::now();
    auto t_mt_init_start = clock::now();

    int n_cores = get_cpu_cores();
    SimpleBarrier barrier;
    barrier.init(n_cores + 1);
    std::vector<uint8_t> output(filesize);
    std::vector<pthread_t> workers(n_cores);
    std::vector<WorkerContext> contexts(n_cores);

    size_t chunk = filesize / n_cores;
    for (int i = 0; i < n_cores; ++i) {
        contexts[i] = WorkerContext{
            &barrier, text, pad.data(), output.data(),
            i * chunk,
            (i == n_cores - 1) ? filesize : (i + 1) * chunk
        };
        pthread_create(&workers[i], nullptr, worker_func, &contexts[i]);
    }

    auto t_mt_init_end = clock::now();
    auto t_xor_start = clock::now();

    barrier.wait();

    auto t_xor_end = clock::now();
    auto t_write_start = clock::now();

    std::ofstream fout(outfile, std::ios::binary);
    fout.write(reinterpret_cast<char*>(output.data()), output.size());
    fout.close();

    auto t_write_end = clock::now();

    munmap(text, filesize);

    auto t_end = clock::now();

    auto ms = [](auto d) { return std::chrono::duration_cast<std::chrono::milliseconds>(d).count(); };
    std::cout << "Done.\n";
    std::cout << "[Timing] mmap: " << ms(t_file_end - t_file_start) << " ms\n";
    std::cout << "[Timing] LCG: " << ms(t_lcg_end - t_lcg_start) << " ms\n";
    std::cout << "[Timing] MT init: " << ms(t_mt_init_end - t_mt_init_start) << " ms\n";
    std::cout << "[Timing] XOR: " << ms(t_xor_end - t_xor_start) << " ms\n";
    std::cout << "[Timing] Write: " << ms(t_write_end - t_write_start) << " ms\n";
    std::cout << "[Timing] Total: " << ms(t_end - t_start) << " ms\n";

    return 0;
}
        // std::perror("pthread_create worker");