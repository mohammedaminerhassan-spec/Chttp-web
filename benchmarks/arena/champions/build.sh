#!/usr/bin/env bash
set -euo pipefail
cd benchmarks/arena/champions
mkdir -p out
case "$1" in
  Chttp)
    sudo apt-get install -y llvm-19 ninja-build
    for profile in Chttp Balanced; do
      perf=OFF
      if [[ "$profile" == Chttp ]]; then perf=ON; fi
      cmake -S ../chttp -B "build-$profile" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_TOOLCHAIN_FILE="$PWD/../../../cmake/zig-musl.cmake" \
        -DCHTTP_MAX_PERFORMANCE="$perf" -DCHTTP_ENABLE_LTO=ON
      cmake --build "build-$profile" --target bench_chttp --parallel 3
      cp "build-$profile/bench_chttp" "out/$profile"
      file "out/$profile"
    done ;;
  uWebSockets)
    sudo apt-get install -y rapidjson-dev lld
    git clone --depth 1 --branch v20.51.0 https://github.com/uNetworking/uWebSockets.git uws
    git -C uws submodule update --init --depth 1 uSockets
    make -C uws/uSockets -j3 CC=clang
    clang++ -flto -fuse-ld=lld -std=c++20 -O3 -DUWS_NO_ZLIB -DLIBUS_NO_SSL -Iuws/src -Iuws/uSockets/src uwebsockets.cpp uws/uSockets/uSockets.a -pthread -o out/uWebSockets ;;
  Cinatra)
    sudo apt-get install -y rapidjson-dev libasio-dev
    git init -q cin
    git -C cin fetch --depth 1 https://github.com/qicosmos/cinatra.git fe63c0d8e7876f69b7e465a3181e3eda8121bbfd
    git -C cin checkout -q FETCH_HEAD
    git -C cin rev-parse HEAD
    g++ -O3 -std=c++20 -Icin/include -Icin/include/cinatra/ylt -Icin/include/cinatra/ylt/standalone cinatra.cpp -pthread -lz -lssl -lcrypto -o out/Cinatra ;;
  H2O)
    sudo apt-get install -y libh2o-evloop-dev libjson-c-dev
    gcc -O3 h2o.c -lh2o-evloop -ljson-c -pthread -o out/H2O ;;
  Drogon)
    sudo apt-get install -y rapidjson-dev libjsoncpp-dev uuid-dev zlib1g-dev ninja-build
    git clone --depth 1 --recurse-submodules --shallow-submodules --branch v1.9.11 https://github.com/drogonframework/drogon.git dg
    cmake -G Ninja -S dg -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_CTL=OFF -DBUILD_EXAMPLES=OFF -DBUILD_ORM=OFF -DBUILD_TESTING=OFF -DBUILD_SHARED_LIBS=OFF -DBUILD_DOC=OFF -DBUILD_BROTLI=OFF -DCMAKE_INSTALL_PREFIX="$PWD/sdk"
    cmake --build build --parallel 3
    cmake --install build
    printf '%s\n' 'cmake_minimum_required(VERSION 3.16)' 'project(bench CXX)' 'find_package(Drogon CONFIG REQUIRED)' 'set(CMAKE_CXX_STANDARD 20)' 'add_executable(Drogon drogon.cpp)' 'target_link_libraries(Drogon PRIVATE Drogon::Drogon)' > CMakeLists.txt
    cmake -S . -B app -DCMAKE_CXX_STANDARD=20 -DCMAKE_PREFIX_PATH="$PWD/sdk" -DCMAKE_BUILD_TYPE=Release
    cmake --build app
    cp app/Drogon out/ ;;
  Ntex)
    cargo build --release --manifest-path ntex/Cargo.toml
    cp ntex/target/release/champion-ntex out/Ntex ;;
  Vertx)
    mkdir -p out/Vertx
    mvn -q -f vertx/pom.xml dependency:copy-dependencies -DoutputDirectory="$PWD/out/Vertx"
    javac --release 17 -cp 'out/Vertx/*' -d out/Vertx vertx/Server.java ;;
  Actix)
    cargo build --release --manifest-path ../actix/Cargo.toml
    cp ../actix/target/release/bench_actix out/Actix ;;
  Hyper)
    cargo build --release --manifest-path hyper/Cargo.toml
    cp hyper/target/release/bench_hyper out/Hyper ;;
  May|Axum)
    bin=may
    if [[ "$1" == Axum ]]; then bin=axum_server; fi
    cargo build --release --manifest-path rust/Cargo.toml --bin "$bin"
    cp "rust/target/release/$bin" "out/$1" ;;
  Go)
    (cd go && go mod tidy && go build -trimpath -o ../out/Go .) ;;
  Kestrel)
    dotnet publish dotnet/Kestrel.csproj -c Release -o out/Kestrel ;;
esac
