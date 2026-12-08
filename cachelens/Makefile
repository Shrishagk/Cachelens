CXX      ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra
HDRS      = $(wildcard include/*.hpp)

all: cachelens

# the dashboard page is embedded in the binary, so the report works offline from a single file
include/dashboard_html.hpp: assets/dashboard.html
	( echo 'static const char* DASHBOARD_HTML = R"CLHTML('; cat $<; echo ')CLHTML";' ) > $@

cachelens: src/main.cpp $(HDRS) include/dashboard_html.hpp
	$(CXX) $(CXXFLAGS) -Iinclude -o $@ src/main.cpp

test: cachelens
	sh tests/run_tests.sh

clean:
	rm -f cachelens replay lru_gap bench ttl_refill legacy/redis_sizer include/dashboard_html.hpp

replay: tools/replay.cpp
	$(CXX) $(CXXFLAGS) -pthread -o $@ tools/replay.cpp

legacy/redis_sizer: legacy/redis_sizer.cpp include/lru_curve.hpp
	$(CXX) $(CXXFLAGS) -Iinclude -o $@ legacy/redis_sizer.cpp

# three example dashboards from generated demo traces (about 20 s)
demo: cachelens
	mkdir -p examples
	./cachelens gen normal -o examples/normal.csv --requests 600000
	./cachelens gen churn  -o examples/churn.csv  --requests 600000
	./cachelens analyze examples/churn.csv --target 90 --html examples/analyze.html
	./cachelens compare examples/normal.csv examples/churn.csv --labels "normal traffic,heavy temporary writes" --target 90 --html examples/compare.html
	./cachelens validate examples/churn.csv --max-events 200000 --html examples/validate.html

# research programs behind PROOF.md (unchanged)
lru_gap: research/lru_gap.cpp
	$(CXX) $(CXXFLAGS) -o $@ research/lru_gap.cpp
bench: research/bench.cpp include/lru_curve.hpp
	$(CXX) $(CXXFLAGS) -Iinclude -o $@ research/bench.cpp
ttl_refill: research/ttl_refill.cpp include/lru_curve.hpp
	$(CXX) $(CXXFLAGS) -Iinclude -o $@ research/ttl_refill.cpp

.PHONY: all test clean demo
