// Runs the runtime build-dispatcher locator against the REAL Simulation_x64.dll of the
// installed game, mapped without running any of its code (DONT_RESOLVE_DLL_REFERENCES).
// usage: test_build <path to Simulation_x64.dll>

#include <string>

#include "test_common.h"

int main(int argc, char** argv) {
    test::Checker c;
    if (argc < 2) {
        std::printf("usage: test_build <Simulation_x64.dll>\n");
        return 2;
    }
    const std::string path = argv[1];
    HMODULE sim = LoadLibraryExA(path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    c.check(sim != nullptr, "map Simulation_x64.dll (no code executed)");
    if (!sim) return c.finish("test_build");

    HMODULE dll = LoadLibraryW(test::dll_path().c_str());
    using Probe = uint32_t (*)(const wchar_t*, char*, uint32_t);
    auto probe = test::get<Probe>(dll, "cts4p_debug_build_probe");
    c.check(probe != nullptr, "probe export present");
    if (!probe) return c.finish("test_build");
    char out[4096]{};
    probe(L"Simulation_x64.dll", out, sizeof(out));
    const std::string r(out);
    std::printf("    %s\n", r.c_str());
    c.check(r.find("\"found\":true") != std::string::npos, "dispatcher located");
    c.check(r.find("\"how\":\"aob\"") != std::string::npos, "located by the AOB signature (unique match)");
    // Addresses move with every game patch; the runtime finds them by signature, so only
    // require that each one was found (the probe prints the current values above).
    c.check(r.find("\"rva\":") != std::string::npos, "dispatcher RVA reported");
    c.check(r.find("\"validated\":true") != std::string::npos, "validated by message-id constants in the body");
    c.check(r.find("\"vtable_PkgRequestBuildBuyOpMsg\":") != std::string::npos, "RTTI resolver finds PkgRequestBuildBuyOpMsg");
    c.check(r.find("\"vtable_LotOperations\":") != std::string::npos, "RTTI resolver finds LotOperations");
    c.check(r.find("\"rva_ExecuteBuildBuyOp\":") != std::string::npos, "located ExecuteBuildBuyOp (live-mode replication)");
    c.check(r.find("\"rva_IsUserInBuildBuy\":") != std::string::npos, "located IsUserInBuildBuy (live-mode replication)");
    c.check(r.find("\"rva_ApplyBuildBuyOp\":") != std::string::npos, "located ApplyBuildBuyOp (live-mode replication)");
    c.check(r.find("\"rva_SendBBOpFailed\":") != std::string::npos, "located SendBBOpFailed (live-mode replication)");
    return c.finish("test_build");
}
