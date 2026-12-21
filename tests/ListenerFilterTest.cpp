#include "ListenerFilter.h"
#include <iostream>

using runner::ListenerFilter;
using Json = nlohmann::json;

static void check(bool condition) {
	if (!condition)
		throw std::runtime_error("listener filter test failed");
}

int main() {
	ListenerFilter all(Json::object()), reset({{"exclude", Json::array()}});
	ListenerFilter none({{"include", Json::array()}});
	check(all.unfiltered() && reset.unfiltered() && !none.accepts("/foo"));
	ListenerFilter controls({{"include", {"/rnbo/inst/*/params/**", "/a/**/b", "/mapped", "/literal?[]"}},
	                         {"exclude", {"/rnbo/inst/*/params/**/normalized"}}});
	for (auto path : {"/rnbo/inst/42/params/group/foo", "/rnbo/inst/0/params", "/a/b", "/a/x/y/b", "/mapped",
	                  "/literal?[]"})
		check(controls.accepts(path));
	for (auto path : {"/rnbo/inst/0/params/normalized", "/rnbo/inst/0/params/a/b/normalized", "/a/b/c",
	                  "/mapped/extra", "/Mapped", "/rnbo/inst/a/b/params/x", "/literalxyz"})
		check(!controls.accepts(path));
	ListenerFilter noMidi({{"exclude", {"/rnbo/inst/*/midi/out"}}});
	for (int i = 0; i < 2048; ++i) {
		auto addr = "/rnbo/inst/" + std::to_string(i) + "/midi/out";
		check(!noMidi.accepts(addr) && noMidi.accepts(addr + "put"));
	}
	std::string chain, addr;
	for (int i = 0; i < 63; ++i)
		chain += "/**";
	for (int i = 0; i < 5000; ++i)
		addr += "/x";
	ListenerFilter deep({{"include", {chain + "/z"}}});
	check(!deep.accepts(addr) && deep.accepts(addr + "/z"));
	for (auto text : {"null", "[]", R"({"bogus":[]})", R"({"include":null})", R"({"exclude":"x"})",
	                  R"({"include":[5]})", R"({"exclude":["foo"]})", R"({"include":["/x//y"]})",
	                  R"({"include":["/x/"]})", R"({"exclude":["/x*"]})", R"({"include":["/***"]})",
	                  R"({"include":[""]})", R"({"include":["/a\u0000b"]})"}) {
		try {
			ListenerFilter bad(Json::parse(text));
			return 1;
		} catch (const std::invalid_argument&) {
		}
	}
	for (auto list : {Json({chain + "/a/b"}), Json({"/" + std::string(512, 'x')}),
	                  Json(std::vector<std::string>(33, "/a"))}) {
		try {
			ListenerFilter bad({{"include", list}});
			return 1;
		} catch (const std::invalid_argument&) {
		}
	}
}
