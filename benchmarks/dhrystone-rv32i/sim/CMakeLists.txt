cmake_minimum_required(VERSION 3.25)
project(DhrystoneRV32ISim LANGUAGES CXX)

find_package(pycircuit CONFIG REQUIRED COMPONENTS Runtime)

set(RV32I_GEN "" CACHE PATH "rv32i generated C++ bundle (model/cpp)")
if(NOT EXISTS "${RV32I_GEN}/CMakeLists.txt")
  message(FATAL_ERROR "RV32I_GEN must point at the generated cpp bundle; run scripts/regen_model.sh")
endif()
add_subdirectory("${RV32I_GEN}" generated)

add_executable(dhry_sim dhry_sim.cpp)
target_compile_features(dhry_sim PRIVATE cxx_std_20)
target_link_libraries(dhry_sim PRIVATE pycircuit_modules)
