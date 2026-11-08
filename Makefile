CXX      = g++
CXXFLAGS = -O2 -std=c++17 -Wall -Wextra
BUILD    = build

SRCS_CORE := $(wildcard src/core/*.cpp)

all: $(BUILD)/test_stage1 $(BUILD)/test_stage2

$(BUILD)/test_stage1: src/tests/test_stage1.cpp $(wildcard src/core/*.hpp) $(SRCS_CORE)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ src/tests/test_stage1.cpp $(SRCS_CORE)

$(BUILD)/test_stage2: src/tests/test_stage2.cpp $(wildcard src/core/*.hpp) $(SRCS_CORE)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ src/tests/test_stage2.cpp $(SRCS_CORE)

$(BUILD)/test_sim_extra: src/tests/test_sim_extra.cpp $(wildcard src/core/*.hpp) $(SRCS_CORE)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ src/tests/test_sim_extra.cpp $(SRCS_CORE)

test: $(BUILD)/test_stage1 $(BUILD)/test_stage2 $(BUILD)/test_sim_extra
	./$(BUILD)/test_stage1
	./$(BUILD)/test_stage2
	./$(BUILD)/test_sim_extra

clean:
	rm -rf $(BUILD)

.PHONY: all test clean
