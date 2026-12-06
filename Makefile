# Builds DuckDB with the web UI statically linked.
# DUCKDB_SRCDIR points at a DuckDB source checkout (default: ../duckdb).
DUCKDB_SRCDIR ?= ../duckdb
BUILD ?= reldebug
PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
EXT_CONFIG := $(PROJ_DIR)extension_config.cmake

.PHONY: release reldebug debug test test_e2e clean

release reldebug debug:
	$(MAKE) -C $(DUCKDB_SRCDIR) $@ EXTENSION_CONFIGS="$(EXT_CONFIG)"

test:
	cd $(DUCKDB_SRCDIR) && ./build/$(BUILD)/test/run "*web.test"

test_e2e:
	python3 $(PROJ_DIR)scripts/e2e_test.py $(abspath $(DUCKDB_SRCDIR))/build/$(BUILD)/duckdb
