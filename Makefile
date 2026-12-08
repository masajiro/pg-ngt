EXTENSION = pg_ngt
MODULE_big = pg_ngt
DATA = $(wildcard sql/pg_ngt--*.sql)
DOCS = README.md LICENSE THIRD_PARTY_NOTICES.md build/licenses/NGT-LICENSE.txt build/licenses/NGT-README.md
OBJS = src/pg_ngt.o src/pg_ngt_snapshot.o src/ngt_engine.o

PG_CONFIG ?= pg_config
NGT_SOURCE ?= $(CURDIR)/vendor/NGT
NGT_BUILD ?= $(CURDIR)/build/native
NGT_STATIC ?= $(NGT_BUILD)/lib/NGT/libngt.a
PGVECTOR_INCLUDE ?= $(shell $(PG_CONFIG) --includedir-server)/extension/vector

PG_CPPFLAGS += -I$(PGVECTOR_INCLUDE) -I$(srcdir)/src
PG_CPPFLAGS += -I$(NGT_SOURCE)/lib -I$(NGT_BUILD)/upstream/lib
PG_CXXFLAGS += -std=c++17 -fPIC -fopenmp -fvisibility=hidden
SHLIB_LINK += $(NGT_STATIC) -lstdc++ -lgomp -lpthread -lm
# Hide statically linked NGT symbols to avoid collisions with other extensions.
SHLIB_LINK += -Wl,--exclude-libs,ALL

REGRESS = ngt ngt_edge
REGRESS_OPTS = --inputdir=test --load-extension=vector --load-extension=pg_ngt

PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)

src/ngt_engine.o: src/ngt_engine.cpp src/ngt_engine.h $(NGT_STATIC)
src/pg_ngt.o: src/pg_ngt.c src/ngt_engine.h src/pg_ngt_snapshot.h
src/pg_ngt_snapshot.o: src/pg_ngt_snapshot.c src/pg_ngt_snapshot.h src/ngt_engine.h
pg_ngt.so: $(NGT_STATIC)

.PHONY: ngt
ngt:
	bash scripts/build-ngt.sh

.PHONY: test-engine
test-engine: src/ngt_engine.o
	$(CXX) -std=c++17 -Isrc test/engine.cpp src/ngt_engine.o $(NGT_STATIC) -fopenmp -lpthread -o build/test-engine
	bash scripts/test-engine.sh

$(NGT_STATIC):
	@echo "Build NGT first: bash scripts/build-ngt.sh" >&2
	@exit 1

all install: build/licenses/NGT-LICENSE.txt build/licenses/NGT-README.md

build/licenses/NGT-LICENSE.txt: $(NGT_SOURCE)/LICENSE
	mkdir -p build/licenses
	cp $< $@

build/licenses/NGT-README.md: $(NGT_SOURCE)/README.md
	mkdir -p build/licenses
	cp $< $@
