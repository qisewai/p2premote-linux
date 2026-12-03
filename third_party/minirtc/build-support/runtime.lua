if is_os("windows") or is_os("linux") then
    target("p2premote_minirtc")
        set_kind("shared")
        set_default(false)
        set_targetdir(os.getenv("P2PREMOTE_MINIRTC_BUILD_OUTPUT") or "$(buildir)/p2premote")
        add_deps("minirtc")
        add_files(path.join(os.projectdir(), "src/api/managed_dll.cpp"))
        add_includedirs(path.join(os.projectdir(), "src/rtc"), path.join(os.projectdir(), "src/api"),
                        path.join(os.projectdir(), "include"))
        if is_os("windows") then
            add_syslinks("winmm", "d3d11", "dxgi", "dxguid", "mfplat", "mf", "mfuuid",
                        "wmcodecdspuuid", "ole32", "oleaut32", "windowsapp")
        else
            -- Keep bundled dependencies private to the shared library.
            add_shflags("-Wl,--version-script=" .. path.join(os.scriptdir(), "linux-exports.map"), {force = true})
        end
    target_end()
end
