target("openh264_desktop_cadence_test")
    set_kind("binary")
    set_default(false)
    set_languages("c++17")
    add_deps("minirtc")
    add_files(path.join(os.scriptdir(), "openh264_desktop_cadence_test.cpp"))
    if is_plat("windows") then
        add_syslinks("winmm")
    end
    add_tests("default")
target_end()
