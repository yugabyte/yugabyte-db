// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License.  You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied.  See the License for the specific language governing permissions and limitations
// under the License.
//

#pragma once

#include <atomic>

// Each shared library linked with -fprofile-instr-generate carries its own copy of the LLVM profile
// runtime, so __llvm_profile_write_file only writes the counters of the library that calls it. In
// the cov build type, llvm_profile_hook.cc is compiled into every shared library and adds that
// library's runtime entry points to yb_llvm_profile_modules.
struct YbLlvmProfileModule {
  void (*set_filename)(const char* filename_pattern);
  void (*write_and_reset)();
  YbLlvmProfileModule* next;
};

// Defined in every library that compiles llvm_profile_hook.cc; the dynamic linker binds all of
// those definitions to the first one, so every library pushes onto the same list.
extern "C" std::atomic<YbLlvmProfileModule*> yb_llvm_profile_modules;

// Called by PostgreSQL backends (postgres.c), which are C and cannot walk the list.
extern "C" void yb_llvm_profile_write_and_reset_libraries();
extern "C" void yb_llvm_profile_set_filename_libraries(const char* filename_pattern);
