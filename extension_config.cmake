# Extension config for building DuckDB with the web UI statically linked, e.g.
#   make -C ../duckdb EXTENSION_CONFIGS="$(pwd)/extension_config.cmake"
duckdb_extension_load(web
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    LOAD_TESTS
)
duckdb_extension_statically_link(web)

# SQL autocompletion and formatting in the editor use the autocomplete extension
duckdb_extension_load(autocomplete)
duckdb_extension_statically_link(autocomplete)
