cmake_minimum_required(VERSION 3.22)
project(AncientVoices VERSION 2.0.0)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS version" FORCE)

if(NOT CMAKE_OSX_ARCHITECTURES)
    set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "Build architectures" FORCE)
endif()

# ── Disable Xcode automatic code signing ─────────────────────────────────────
# Prevents "No signing certificate Mac Development found" error when the
# build machine does not have a Mac Development certificate in its keychain.
# Ad-hoc signing is sufficient for local AU/VST3 development and matches
# how MisterMultiVox is built via Projucer without explicit signing config.
set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY "-")
set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_REQUIRED "NO")
set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED "NO")

# 2.0: no Rubber Band. The voice is sung by the neural singer from VocalScribe (Source/Neural, ONNX Runtime loaded at run time);
# the live fallback shifter is in-house (Source/VoiceEngine.h).

# ── JUCE ──────────────────────────────────────────────────────────────────────
add_subdirectory(JUCE)

juce_add_plugin(AncientVoices
    COMPANY_NAME                "Tully EDM Vibe"
    BUNDLE_ID                   "com.TullyEDMVibe.AncientVoices"
    PLUGIN_MANUFACTURER_CODE    Tull
    PLUGIN_CODE                 Avox
    FORMATS                     VST3 AU Standalone
    PRODUCT_NAME                "Ancient Voices"
    ICON_BIG                 "${CMAKE_CURRENT_SOURCE_DIR}/Resources/TullyIcon.png"
    IS_SYNTH                    FALSE
    NEEDS_MIDI_INPUT            TRUE
    NEEDS_MIDI_OUTPUT           FALSE
    IS_MIDI_EFFECT              FALSE
    EDITOR_WANTS_KEYBOARD_FOCUS FALSE
    VST3_CATEGORIES             "Fx"
    AU_MAIN_TYPE                kAudioUnitType_MusicEffect
    # Prevents JUCE from injecting network.client and
    # temporary-exception.files.all.read-write into the Info.plist
    # resourceUsage block. Logic Pro's sandbox host blocks any AU
    # that declares those exceptions and shows a black window instead
    # of loading the custom Cocoa UI.
    NEEDS_CURL                  FALSE
    NEEDS_WEB_BROWSER           FALSE
)

juce_generate_juce_header(AncientVoices)

target_sources(AncientVoices PRIVATE
    Source/PluginProcessor.cpp
    Source/PluginEditor.cpp
)

target_include_directories(AncientVoices PRIVATE
    Source
)

target_compile_definitions(AncientVoices PUBLIC
    JUCE_STRICT_REFCOUNTEDPOINTER=1
    JUCE_VST3_CAN_REPLACE_VST2=0
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_DISPLAY_SPLASH_SCREEN=0
)

if(NOT MSVC)   # clang/gcc warning flags (MSVC reads -W as /W and fails)
target_compile_options(AncientVoices PRIVATE
    -Wno-sign-conversion
    -Wno-conversion
    -Wno-shorten-64-to-32
    -Wno-switch-enum
    -Wno-float-equal
    -Wno-shadow
    -Wno-unused-parameter
    -Wno-pedantic
    -Wno-deprecated
)
endif()

target_link_libraries(AncientVoices
    PRIVATE
        juce::juce_audio_utils
        juce::juce_dsp
        juce::juce_gui_basics
        juce::juce_gui_extra
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
# ---- 2.0: a DAW session without the DAW (Tests/NeuralHost.cpp): LISTEN, learn, the neural choir sings, play back ----
if(AV_TESTS)
juce_add_console_app(AVNeural PRODUCT_NAME "AVNeural")
juce_generate_juce_header(AVNeural)
target_sources(AVNeural PRIVATE Tests/NeuralHost.cpp Source/PluginProcessor.cpp Source/PluginEditor.cpp)
target_include_directories(AVNeural PRIVATE Source)
target_compile_definitions(AVNeural PUBLIC JUCE_MODAL_LOOPS_PERMITTED=1 JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 TULLY_QA_UNLOCK=1
    JucePlugin_Name="Ancient Voices" JucePlugin_VersionString="2.0.0")
target_compile_options(AVNeural PRIVATE -Wno-everything)
target_link_libraries(AVNeural PRIVATE juce::juce_audio_utils juce::juce_dsp juce::juce_recommended_config_flags)
endif()
