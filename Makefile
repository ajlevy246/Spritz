# Spritz - toy raytracer + interactive harness
# Concurrency work (concurrent BVH course project) lives in concurrent_bvh/.

CXX      := g++
CXXFLAGS := -std=c++20 -O3 -march=native -Iinclude
LDFLAGS  := -pthread

SRC_DIR := src
BUILD   := build
LIB     := $(BUILD)/libspritz.a
TARGET  := spritz

# All library sources: src/*.cpp plus src/<module>/*.cpp
SRC_FILES := $(wildcard $(SRC_DIR)/*.cpp) $(wildcard $(SRC_DIR)/*/*.cpp)
SRC_OBJS  := $(patsubst %.cpp,$(BUILD)/%.o,$(SRC_FILES))

# src/benchmark.cpp (course experiment harness) will define its own main();
# keep it out of the library so it never collides with main.cpp.
LIB_OBJS := $(filter-out $(BUILD)/src/benchmark.o,$(SRC_OBJS))
MAIN_OBJ := $(BUILD)/main.o

.PHONY: all run clean debug tsan tsan-test test benchmark

all: $(TARGET)

$(LIB): $(LIB_OBJS)
	@mkdir -p $(dir $@)
	ar rcs $@ $^

$(TARGET): $(LIB) $(MAIN_OBJ)
	$(CXX) $(MAIN_OBJ) $(LIB) -o $@ $(LDFLAGS)

$(BUILD)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

run: $(TARGET)
	./$(TARGET)

# ----- debug build (gdb/valgrind friendly) -----

DBUILD  := build_debug
DTARGET := spritz_debug

debug: $(DTARGET)

$(DTARGET): $(patsubst %.cpp,$(DBUILD)/%.o,$(SRC_FILES)) $(DBUILD)/main.o
	$(CXX) $^ -o $@ $(LDFLAGS)

$(DBUILD)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) -std=c++20 -Og -g -Iinclude -c $< -o $@

# ----- thread sanitizer build (concurrent BVH work) -----

TSANBUILD  := build_tsan
TSANTARGET := spritz_tsan

# Same exclusion as LIB_OBJS: src/benchmark.cpp defines its own main() plus
# the stb/imageio implementations, so linking it next to main.o collides.
TSAN_LIB_OBJS := \
    $(filter-out $(TSANBUILD)/src/benchmark.o, \
                 $(patsubst %.cpp,$(TSANBUILD)/%.o,$(SRC_FILES)))

tsan: $(TSANTARGET)

$(TSANTARGET): $(TSAN_LIB_OBJS) $(TSANBUILD)/main.o
	$(CXX) $^ -o $@ $(LDFLAGS) -fsanitize=thread -g

$(TSANBUILD)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) -std=c++20 -O1 -g -Iinclude -fsanitize=thread -c $< -o $@

# ThreadSanitizer builds of the concurrent test suites. Stage 4.2 runs the
# lifetime stress test under TSan; Stage 5 (D19) adds test_stage5, which
# exercises AsyncBuilder / SceneStore / ThreadPool / counted traversal
# together. On WSL2, TSan dies at init with the default memory mappings;
# run them with ASLR off:
#   setarch $(uname -m) -R ./build_tsan/test_concurrent
#   setarch $(uname -m) -R ./build_tsan/test_stage5

TSAN_TEST_TARGET := $(TSANBUILD)/test_concurrent
TSAN_STAGE5_TARGET := $(TSANBUILD)/test_stage5

tsan-test: $(TSAN_TEST_TARGET) $(TSAN_STAGE5_TARGET)

$(TSAN_TEST_TARGET): $(TSANBUILD)/tests/test_concurrent.o \
                     $(TSANBUILD)/tests/stb_impl.o $(TSAN_LIB_OBJS)
	$(CXX) $^ -o $@ $(LDFLAGS) -fsanitize=thread

$(TSAN_STAGE5_TARGET): $(TSANBUILD)/tests/test_stage5.o \
                       $(TSANBUILD)/tests/stb_impl.o $(TSAN_LIB_OBJS)
	$(CXX) $^ -o $@ $(LDFLAGS) -fsanitize=thread

# ----- tests -----

TEST_TARGET := $(BUILD)/test_mesh_bvh
TEST_REFIT_TARGET := $(BUILD)/test_refit
TEST_CONCURRENT_TARGET := $(BUILD)/test_concurrent
TEST_STAGE5_TARGET := $(BUILD)/test_stage5

test: $(TEST_TARGET) $(TEST_REFIT_TARGET) $(TEST_CONCURRENT_TARGET) $(TEST_STAGE5_TARGET)
	./$(TEST_TARGET)
	./$(TEST_REFIT_TARGET)
	./$(TEST_CONCURRENT_TARGET)
	./$(TEST_STAGE5_TARGET)

$(TEST_TARGET): tests/test_mesh_bvh.cpp tests/stb_impl.cpp $(LIB)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(TEST_REFIT_TARGET): tests/test_refit.cpp tests/stb_impl.cpp $(LIB)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(TEST_CONCURRENT_TARGET): tests/test_concurrent.cpp tests/stb_impl.cpp $(LIB)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(TEST_STAGE5_TARGET): tests/test_stage5.cpp tests/stb_impl.cpp $(LIB)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

# ----- benchmark (course experiment harness) -----
# src/benchmark.cpp defines its own main(); see the LIB_OBJS filter above.

BENCHMARK_TARGET := $(BUILD)/benchmark

benchmark: $(BENCHMARK_TARGET)

$(BENCHMARK_TARGET): src/benchmark.cpp $(LIB)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

clean:
	rm -rf $(BUILD) $(DBUILD) $(TSANBUILD) $(TARGET) $(DTARGET) $(TSANTARGET)