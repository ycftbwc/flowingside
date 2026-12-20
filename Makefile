CXX ?= g++
UNAME_S := $(shell uname -s)
CXXFLAGS := -std=c++23 -O2 -Wall -Wextra -Wno-unused-parameter -fexceptions -pthread -Isrc
LT_FLAGS := -DTORRENT_LINKING_SHARED -DBOOST_ASIO_NO_DEPRECATED -DBOOST_SYSTEM_USE_UTF8 \
            -DTORRENT_ABI_VERSION=2 -DTORRENT_USE_OPENSSL -DTORRENT_USE_LIBCRYPTO \
            -DTORRENT_SSL_PEERS -DOPENSSL_NO_SSL2 -DOPENSSL_NO_SSL3 \
            -DOPENSSL_NO_TLS1 -DOPENSSL_NO_TLS1_1 -DOPENSSL_NO_DTLS1
LDFLAGS := -ltorrent-rasterbar -lcurl -lssh2 -lsqlite3 -lpugixml -lssl -lcrypto -lz -lzstd -lpthread
ifeq ($(UNAME_S),Linux)
CXXFLAGS += -DFLOWINGSIDE_HAVE_URING
LDFLAGS += -luring
endif

SRCS := $(filter-out src/torrent_engine.cpp, $(wildcard src/*.cpp))
OBJS := $(patsubst src/%.cpp, build/obj/%.o, $(SRCS))
LT_OBJ := build/obj/torrent_engine.o

.PHONY: all clean test bench release native

all: build/flowingside

release: CXXFLAGS := -std=c++23 -O3 -DNDEBUG -ffunction-sections -fdata-sections -Wall -Wextra -Wno-unused-parameter -fexceptions -pthread -Isrc
release: LDFLAGS += -Wl,--gc-sections -Wl,-O1 -Wl,--as-needed
release: all

native: CXXFLAGS := -std=c++23 -O3 -march=native -DNDEBUG -ffunction-sections -fdata-sections -Wall -Wextra -Wno-unused-parameter -fexceptions -pthread -Isrc
native: LDFLAGS += -Wl,--gc-sections -Wl,-O1 -Wl,--as-needed
native: all

build/obj:
	@mkdir -p build/obj

build/obj/%.o: src/%.cpp | build/obj
	$(CXX) $(CXXFLAGS) -MMD -MF $(@:.o=.d) -c $< -o $@

$(LT_OBJ): src/torrent_engine.cpp | build/obj
	$(CXX) $(CXXFLAGS) $(LT_FLAGS) -MMD -MF $(@:.o=.d) -c $< -o $@

build/flowingside: $(OBJS) $(LT_OBJ)
	$(CXX) -pthread $^ -o $@ $(LDFLAGS)

test: $(filter-out build/obj/main.o, $(OBJS)) $(LT_OBJ) tests/test_unit.cpp | build/obj
	$(CXX) $(CXXFLAGS) -UNDEBUG -MMD -MF build/obj/test_unit.d -c tests/test_unit.cpp -o build/obj/test_unit.o
	$(CXX) -pthread $(filter-out build/obj/main.o, $(OBJS)) $(LT_OBJ) build/obj/test_unit.o -o build/test_unit $(LDFLAGS)
	./build/test_unit

bench: $(filter-out build/obj/main.o, $(OBJS)) $(LT_OBJ) tests/bench.cpp | build/obj
	$(CXX) $(CXXFLAGS) -MMD -MF build/obj/bench.d -c tests/bench.cpp -o build/obj/bench.o
	$(CXX) -pthread $(filter-out build/obj/main.o, $(OBJS)) $(LT_OBJ) build/obj/bench.o -o build/bench $(LDFLAGS)
	./build/bench

clean:
	rm -rf build

-include $(wildcard build/obj/*.d)
