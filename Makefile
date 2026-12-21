MAKEFLAGS += -j

CC       ?= gcc
TARGET   := bin/logana-engine
USE_SYSTEM_CWIST ?= 0
LIBTTAK  := lib/libttak/lib/libttak.a
CWIST_REPO ?= https://github.com/c4punks/CWIST.git
CWIST_REF  ?= v4.6.4
CWIST_ROOT ?= .deps/cwist
CWIST_LIB  := $(CWIST_ROOT)/libcwist.a
CWIST_CJSON := $(CWIST_ROOT)/lib/cjson/libcjson.a
CWIST_URIPARSER := $(CWIST_ROOT)/lib/uriparser/build/liburiparser.a
CWIST_LSQUIC := $(CWIST_ROOT)/build/lsquic/build/src/liblsquic/liblsquic.a
CWIST_BORINGSSL_SSL := $(CWIST_ROOT)/lib/boringssl/build/libssl.a
CWIST_BORINGSSL_CRYPTO := $(CWIST_ROOT)/lib/boringssl/build/libcrypto.a
CWIST_STAMP := $(CWIST_ROOT)/.logana-cwist-$(CWIST_REF)-ready
CWIST_SYSTEM_SQLITE ?= 0
CWIST_MAKE_ARGS ?= $(if $(filter 1,$(CWIST_SYSTEM_SQLITE)),CWIST_DB=0,CWIST_DB=1 CWIST_SQLITE_FTS5=1) CWIST_HTTP3=1 CWIST_NATS=0 CWIST_PG=0 CWIST_MYSQL=0
CWIST_SQLITE_STAMP := $(CWIST_ROOT)/.logana-cwist-sqlite-ready

SRCDIRS  := . src src/core src/analysis src/analysis/pipeline src/analysis/strategy src/analysis/metrics src/render src/server src/storage src/utils
ifeq ($(USE_SYSTEM_CWIST),1)
INCDIRS  := . include /usr/local/include /usr/local/include/cwist/vendor
LIB_DEPS :=
LINK_LIBS := $(shell pkg-config --libs cwist) -lexpat
else
INCDIRS  := . include lib/libttak/include $(CWIST_ROOT)/include $(CWIST_ROOT)/lib $(CWIST_ROOT)/lib/sqlite3 $(CWIST_ROOT)/lib/boringssl/include
LIB_DEPS := libttak cwist
LINK_LIBS := $(CWIST_LIB) $(LIBTTAK) $(CWIST_CJSON) $(CWIST_URIPARSER) $(CWIST_LSQUIC) $(CWIST_BORINGSSL_SSL) $(CWIST_BORINGSSL_CRYPTO)
endif

CFLAGS   ?= -O3 -std=c17 -Wall -Wextra -Wshadow -pthread -D_GNU_SOURCE -D_REENTRANT -fno-strict-aliasing
CPPFLAGS += $(addprefix -I,$(INCDIRS))
SQLITE_LDFLAGS := $(if $(filter 1,$(CWIST_SYSTEM_SQLITE)),-lsqlite3,)
LDFLAGS  += -pthread -lm $(SQLITE_LDFLAGS) -lssl -lcrypto -ldl -lstdc++ -lz -lcurl -lnghttp2 -lexpat

SRC      := $(sort $(foreach d,$(SRCDIRS),$(wildcard $(d)/*.c)))
SRC      := $(filter-out ./sparse_guard.c,$(SRC))
OBJ      := $(patsubst %.c,obj/%.o,$(SRC))
DEP      := $(OBJ:.o=.d)

.PHONY: all clean dirs libttak cwist prepare-cwist print-src

all: $(TARGET)

libttak:
	$(MAKE) -C lib/libttak clean
	$(MAKE) -C lib/libttak

prepare-cwist: $(CWIST_STAMP) $(CWIST_SQLITE_STAMP)

$(CWIST_STAMP):
	@mkdir -p $(dir $@)
	@if [ ! -d "$(CWIST_ROOT)/.git" ]; then \
		echo "Cloning cwist from $(CWIST_REPO) ($(CWIST_REF))..."; \
		git clone --depth=1 --branch "$(CWIST_REF)" "$(CWIST_REPO)" "$(CWIST_ROOT)"; \
	elif [ "$$(cat "$@" 2>/dev/null)" != "$(CWIST_REF)" ]; then \
		echo "Updating cwist to $(CWIST_REF)..."; \
		git -C "$(CWIST_ROOT)" fetch --depth=1 origin "$(CWIST_REF)" && \
		git -C "$(CWIST_ROOT)" checkout --detach FETCH_HEAD; \
	fi
	@echo "Preparing cwist dependencies..."
	@git -C "$(CWIST_ROOT)" submodule update --init --recursive --depth=1
	@printf '%s\n' "$(CWIST_REF)" > $@

$(CWIST_SQLITE_STAMP): $(CWIST_STAMP)
	@if [ "$(CWIST_SYSTEM_SQLITE)" = "1" ]; then \
		echo "Using system SQLite (building cwist with CWIST_DB=0)..."; \
	fi
	@touch $@

cwist: prepare-cwist
	$(MAKE) -C $(CWIST_ROOT) $(CWIST_MAKE_ARGS)

$(TARGET): $(LIB_DEPS) dirs $(OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(OBJ) $(LINK_LIBS) -o $@ $(LDFLAGS)

ifneq ($(USE_SYSTEM_CWIST),1)
$(OBJ): | $(CWIST_STAMP)
endif

obj/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

dirs:
	@mkdir -p obj $(dir $(TARGET))

sparse_guard: sparse_guard.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -rf obj $(TARGET) sparse_guard
	$(MAKE) -C lib/libttak clean

print-src:
	@printf '%s\n' $(SRC)

-include $(DEP)
