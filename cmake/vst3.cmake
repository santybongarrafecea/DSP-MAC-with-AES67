# SDK de VST3 (Steinberg, licencia MIT desde la versión 3.8). Solo se compila la parte
# de "hosting" que hace falta para cargar plugins, no todo el SDK.
include(FetchContent)
set(DSP_VST3_SDK_DIR "" CACHE PATH "Carpeta de un vst3sdk ya descargado (vacío: se descarga)")
if(DSP_VST3_SDK_DIR)
  set(VST3_SDK ${DSP_VST3_SDK_DIR})
else()
  FetchContent_Declare(vst3sdk
    GIT_REPOSITORY https://github.com/steinbergmedia/vst3sdk.git
    GIT_TAG v3.8.1_build_84
    GIT_SHALLOW TRUE
    GIT_SUBMODULES base pluginterfaces public.sdk
    SOURCE_SUBDIR no-add-subdirectory)
  FetchContent_MakeAvailable(vst3sdk)
  set(VST3_SDK ${vst3sdk_SOURCE_DIR})
endif()

set(VST3_BASE_SOURCES
  ${VST3_SDK}/pluginterfaces/base/conststringtable.cpp
  ${VST3_SDK}/pluginterfaces/base/coreiids.cpp
  ${VST3_SDK}/pluginterfaces/base/funknown.cpp
  ${VST3_SDK}/pluginterfaces/base/ustring.cpp
  ${VST3_SDK}/base/source/baseiids.cpp
  ${VST3_SDK}/base/source/fbuffer.cpp
  ${VST3_SDK}/base/source/fdebug.cpp
  ${VST3_SDK}/base/source/fdynlib.cpp
  ${VST3_SDK}/base/source/fobject.cpp
  ${VST3_SDK}/base/source/fstreamer.cpp
  ${VST3_SDK}/base/source/fstring.cpp
  ${VST3_SDK}/base/source/timer.cpp
  ${VST3_SDK}/base/source/updatehandler.cpp
  ${VST3_SDK}/base/thread/source/fcondition.cpp
  ${VST3_SDK}/base/thread/source/flock.cpp
  ${VST3_SDK}/public.sdk/source/common/commoniids.cpp
  ${VST3_SDK}/public.sdk/source/common/commonstringconvert.cpp
  ${VST3_SDK}/public.sdk/source/common/memorystream.cpp
  ${VST3_SDK}/public.sdk/source/vst/utility/stringconvert.cpp
)

function(dsp_vst3_target_setup t)
  target_include_directories(${t} SYSTEM PUBLIC ${VST3_SDK})
  target_compile_definitions(${t} PUBLIC $<IF:$<CONFIG:Debug>,DEVELOPMENT=1,RELEASE=1>)
  if(APPLE)
    target_link_libraries(${t} PUBLIC "-framework CoreFoundation" "-framework Foundation")
  else()
    target_link_libraries(${t} PUBLIC ${CMAKE_DL_LIBS})
  endif()
endfunction()

# Lo que usa el host para cargar plugins.
add_library(vst3_hosting STATIC
  ${VST3_BASE_SOURCES}
  ${VST3_SDK}/public.sdk/source/vst/vstinitiids.cpp
  ${VST3_SDK}/public.sdk/source/vst/hosting/connectionproxy.cpp
  ${VST3_SDK}/public.sdk/source/vst/hosting/eventlist.cpp
  ${VST3_SDK}/public.sdk/source/vst/hosting/hostclasses.cpp
  ${VST3_SDK}/public.sdk/source/vst/hosting/module.cpp
  ${VST3_SDK}/public.sdk/source/vst/hosting/parameterchanges.cpp
  ${VST3_SDK}/public.sdk/source/vst/hosting/pluginterfacesupport.cpp
  ${VST3_SDK}/public.sdk/source/vst/hosting/processdata.cpp
)
if(APPLE)
  enable_language(OBJCXX)
  target_sources(vst3_hosting PRIVATE
    ${VST3_SDK}/public.sdk/source/vst/hosting/module_mac.mm
    ${VST3_SDK}/public.sdk/source/common/threadchecker_mac.mm)
  set_source_files_properties(
    ${VST3_SDK}/public.sdk/source/vst/hosting/module_mac.mm
    ${VST3_SDK}/public.sdk/source/common/threadchecker_mac.mm
    PROPERTIES COMPILE_FLAGS "-fobjc-arc")
else()
  target_sources(vst3_hosting PRIVATE
    ${VST3_SDK}/public.sdk/source/vst/hosting/module_linux.cpp
    ${VST3_SDK}/public.sdk/source/common/threadchecker_linux.cpp)
  target_link_libraries(vst3_hosting PUBLIC stdc++fs)
endif()
dsp_vst3_target_setup(vst3_hosting)
set_target_properties(vst3_hosting PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(vst3_hosting PRIVATE -w)

# Plugin VST3 mínimo para los tests (ganancia con latencia declarada).
function(dsp_add_test_vst3 name src)
  add_library(${name} MODULE
    ${src}
    ${VST3_BASE_SOURCES}
    ${VST3_SDK}/public.sdk/source/vst/vstinitiids.cpp
    ${VST3_SDK}/public.sdk/source/vst/vstsinglecomponenteffect.cpp
    ${VST3_SDK}/public.sdk/source/vst/vstcomponentbase.cpp
    ${VST3_SDK}/public.sdk/source/vst/vstbus.cpp
    ${VST3_SDK}/public.sdk/source/vst/vstparameters.cpp
    ${VST3_SDK}/public.sdk/source/common/pluginview.cpp
    ${VST3_SDK}/public.sdk/source/main/pluginfactory.cpp
    ${VST3_SDK}/public.sdk/source/main/moduleinit.cpp)
  dsp_vst3_target_setup(${name})
  target_compile_options(${name} PRIVATE -w)
  set(bundle ${CMAKE_BINARY_DIR}/test-vst3/${name}.vst3)
  if(APPLE)
    target_sources(${name} PRIVATE ${VST3_SDK}/public.sdk/source/main/macmain.cpp)
    set_target_properties(${name} PROPERTIES
      BUNDLE TRUE BUNDLE_EXTENSION vst3
      LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/test-vst3
      MACOSX_BUNDLE_BUNDLE_NAME ${name})
  else()
    target_sources(${name} PRIVATE ${VST3_SDK}/public.sdk/source/main/linuxmain.cpp)
    set_target_properties(${name} PROPERTIES PREFIX "" SUFFIX ".so"
      LIBRARY_OUTPUT_DIRECTORY ${bundle}/Contents/${CMAKE_SYSTEM_PROCESSOR}-linux)
  endif()
endfunction()
