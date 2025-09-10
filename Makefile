
CXX := g++
CXXFLAGS := -O2 -Wall -Wextra -pedantic -std=c++17
LDFLAGS := -pthread

TARGET := otp
SRC := otp.cpp


.PHONY: all clean autotest autotest_bench


#
# [Timing] mmap:   время чтения и отображения входного файла в память
# [Timing] LCG:    время генерации псевдослучайной последовательности (ПСП) в отдельном потоке
# [Timing] MT init: время инициализации и запуска рабочих потоков (воркеров)
# [Timing] XOR:    время побитового сложения (шифрования/дешифрования) в воркерах
# [Timing] Write:  время записи результата в выходной файл
# [Timing] Total:  полное время выполнения программы
#
autotest_bench: $(TARGET)
	@mkdir -p benchdata
	@echo "==================== BENCHMARK: OTP PERFORMANCE ===================="
	@echo "Формат вывода:"
	@echo "[Timing] mmap   - чтение и отображение файла в память (ms)"
	@echo "[Timing] LCG    - генерация ПСП (ms)"
	@echo "[Timing] MT init- запуск потоков (ms)"
	@echo "[Timing] XOR    - шифрование/дешифрование (ms)"
	@echo "[Timing] Write  - запись результата (ms)"
	@echo "[Timing] Total  - общее время (ms)"
	@echo "==============================================================="
	@for sz in 1M 10M 50M 100M 200M 500M 1G; do \
	  echo "Генерация файла benchdata/test_$$sz.bin..."; \
	  head -c $$(( $$(echo $$sz | sed 's/M/*1024*1024/;s/G/*1024*1024*1024/') )) </dev/urandom > benchdata/test_$$sz.bin; \
	done
	@for sz in 1M 10M 50M 100M 200M 500M 1G; do \
	  echo "\n=== Тест $$sz ==="; \
	  printf "  %-10s | %-10s | %-10s\n" "Файл" "Этап" "Время (мс)"; \
	  echo "[BENCH] Encrypting benchdata/test_$$sz.bin..."; \
	  ./$(TARGET) -i benchdata/test_$$sz.bin -o benchdata/test_$$sz.enc -x 4212 -a 84589 -c 45989 -m 217728 > benchdata/bench_$$sz.log; \
	  echo "[BENCH] Decrypting benchdata/test_$$sz.enc..."; \
	  ./$(TARGET) -i benchdata/test_$$sz.enc -o benchdata/test_$$sz.dec -x 4212 -a 84589 -c 45989 -m 217728 >> benchdata/bench_$$sz.log; \
	  diff benchdata/test_$$sz.bin benchdata/test_$$sz.dec && echo "[OK] $$sz" || echo "[FAIL] $$sz"; \
	  grep '\[Timing\]' benchdata/bench_$$sz.log | while read line; do \
	    stage=$$(echo $$line | cut -d']' -f2 | cut -d':' -f1 | xargs); \
	    val=$$(echo $$line | grep -o '[0-9]\+' | tail -1); \
	    printf "  %-10s | %-10s | %-10s\n" "$$sz" "$$stage" "$$val"; \
	  done; \
	done
	@echo "==============================================================="
	@echo "[BENCH] Done."

bench_clean:
	rm -rf benchdata

all: $(TARGET)

$(TARGET): $(SRC)
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDFLAGS)

clean:
	rm -f $(TARGET) output.txt cypher.txt decrypted.txt

autotest: $(TARGET) input.txt
	@echo "[1/3] Encrypting..."
	./$(TARGET) -i input.txt -o cypher.txt -x 4212 -a 84589 -c 45989 -m 217728
	@echo "[2/3] Decrypting..."
	./$(TARGET) -i cypher.txt -o decrypted.txt -x 4212 -a 84589 -c 45989 -m 217728
	@echo "[3/3] Checking..."
	diff input.txt decrypted.txt && echo "[OK] Autotest passed" || (echo "[FAIL] Files differ" && exit 1)


