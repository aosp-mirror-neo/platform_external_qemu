# Let's add in the library
android_add_library(
  TARGET car-service-impl
  # SHARED # Testing only
  LICENSE Apache-2.0
  SOURCE_DIR
  src
  SRC android/emulation/control/incubating/CarService.cpp
      android/emulation/control/incubating/CarVhalEventBridge.cpp
  DEPS android-emu-agents
       android-emu-base
       android-emu-feature
       android-emu-hardware
       android-emu-protos
       android-grpc-utils
       car-service
       protobuf::libprotobuf
       qemu-host-common-headers)
target_include_directories(car-service-impl PUBLIC include PRIVATE src)

target_link_libraries(car-service-impl PUBLIC car-service grpc++)

android_add_test(
  TARGET car-service-impl_unittests
  SOURCE_DIR test
  SRC android/emulation/control/incubating/CarService_unittest.cpp
  DEPS android-emu-agents
       android-emu-base
       android-emu-hardware
       android-emu-protos
       car-service
       car-service-impl
       gmock_main
       grpc++
       protobuf::libprotobuf
       qemu-host-common-headers)
target_include_directories(car-service-impl_unittests PRIVATE src test)
