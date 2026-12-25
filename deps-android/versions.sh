# deps-android 依赖清单（版本 + 下载源）——唯一真源
#
# 网络：fetch.sh 默认使用 curl 的网络配置；需要额外代理时设置 OBS_PROXY。
#
# zlib 不在此列：直接使用 NDK sysroot 自带的 libz.a / zlib.h。
# luajit / fdk-aac：供 frontend-tools Lua 脚本与 obs-libfdk 音频编码器使用。

# 依赖分组（按移植阶段）：
#   core    -> 阶段1 libobs 必需
#   usb     -> 阶段2 USB 采集必需
#   filters -> 阶段3 滤镜/文字源必需
#   output  -> 阶段4 推流/录制必需
DEP_BATCHES="core usb filters output"

dep_version() {
  case "$1" in
    simde)    echo 0.8.2 ;;
    uthash)   echo 2.3.0 ;;
    nlohmann-json) echo 3.11.3 ;;
    jansson)  echo 2.14 ;;
    x264)     echo master ;;
    x265)     echo 3.6 ;;
    aom)      echo 3.10.0 ;;
    srt)      echo 1.5.4 ;;
    srtla)    echo main ;;
    cjson)    echo 1.7.19 ;;
    librist)  echo 0.2.11 ;;
    libxml2)  echo 2.15.4 ;;
    ffmpeg)   echo 8.0.3 ;;
    libusb)   echo 1.0.28 ;;
    libjpeg-turbo) echo 3.1.0 ;;
    speexdsp) echo 1.2.1 ;;
    rnnoise)  echo master ;;
    freetype) echo 2.13.3 ;;
    mbedtls)  echo 3.6.4 ;;
    openssl)  echo 3.5.9 ;;
    curl)     echo 8.15.0 ;;
    luajit)   echo b82d612fe6d4d9901e63cb9fb9d7ddd201b03180 ;;
    fdk-aac)  echo 2.0.3 ;;
    *)        echo "" ;;
  esac
}

dep_url() {
  local v
  v=$(dep_version "$1")
  case "$1" in
    simde)    echo "https://github.com/simd-everywhere/simde/archive/refs/tags/v${v}.tar.gz" ;;
    uthash)   echo "https://github.com/troydhanson/uthash/archive/refs/tags/v${v}.tar.gz" ;;
    nlohmann-json) echo "https://github.com/nlohmann/json/releases/download/v${v}/json.tar.xz" ;;
    jansson)  echo "https://github.com/akheron/jansson/archive/refs/tags/v${v}.tar.gz" ;;
    x264)     echo "https://code.videolan.org/videolan/x264/-/archive/${v}/x264-${v}.tar.bz2" ;;
    srt)      echo "https://github.com/Haivision/srt/archive/refs/tags/v${v}.tar.gz" ;;
    srtla)    echo "https://github.com/BELABOX/srtla/archive/refs/heads/${v}.tar.gz" ;;
    cjson)    echo "https://github.com/DaveGamble/cJSON/archive/refs/tags/v${v}.tar.gz" ;;
    librist)  echo "https://deb.debian.org/debian/pool/main/libr/librist/librist_${v}+dfsg.orig.tar.xz" ;;
    libxml2)  echo "https://download.gnome.org/sources/libxml2/${v%.*}/libxml2-${v}.tar.xz" ;;
    ffmpeg)   echo "https://ffmpeg.org/releases/ffmpeg-${v}.tar.xz" ;;
    x265)     echo "https://github.com/Multicorewareinc/x265/releases/download/${v}/x265_${v}.tar.gz" ;;
    aom)      echo "https://storage.googleapis.com/aom-releases/libaom-${v}.tar.gz" ;;
    libusb)   echo "https://github.com/libusb/libusb/archive/refs/tags/v${v}.tar.gz" ;;
    libjpeg-turbo) echo "https://github.com/libjpeg-turbo/libjpeg-turbo/archive/refs/tags/${v}.tar.gz" ;;
    speexdsp) echo "https://github.com/xiph/speexdsp/archive/refs/tags/SpeexDSP-${v}.tar.gz" ;;
    rnnoise)  echo "https://github.com/xiph/rnnoise/archive/refs/heads/${v}.tar.gz" ;;
    freetype) echo "https://downloads.sourceforge.net/project/freetype/freetype2/${v}/freetype-${v}.tar.gz" ;;
    mbedtls)  echo "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-${v}/mbedtls-${v}.tar.bz2" ;;
    openssl)  echo "https://github.com/openssl/openssl/releases/download/openssl-${v}/openssl-${v}.tar.gz" ;;
    curl)     echo "https://github.com/curl/curl/archive/refs/tags/curl-$(echo "$v" | tr '.' '_').tar.gz" ;;
    luajit)   echo "https://github.com/LuaJIT/LuaJIT/archive/${v}.tar.gz" ;;
    fdk-aac)  echo "https://github.com/mstorsjo/fdk-aac/archive/refs/tags/v${v}.tar.gz" ;;
    *)        echo "" ;;
  esac
}

# 每个依赖属于哪个批次
dep_batch() {
  case "$1" in
    simde|uthash|nlohmann-json|jansson|x264|x265|aom|mbedtls|srt|cjson|librist|libxml2|ffmpeg) echo core ;;
    libusb|libjpeg-turbo)            echo usb ;;
    speexdsp|rnnoise|freetype)       echo filters ;;
    curl|openssl|luajit|fdk-aac)     echo output ;;
    *)                               echo unknown ;;
  esac
}

# 批次展开为依赖列表（顺序即编译顺序，含依赖关系）
batch_deps() {
  case "$1" in
    core)    echo "simde uthash nlohmann-json jansson x264 x265 aom mbedtls srt cjson librist libxml2 ffmpeg" ;;
    usb)     echo "libusb libjpeg-turbo" ;;
    filters) echo "speexdsp rnnoise freetype" ;;
    output)  echo "curl openssl luajit fdk-aac" ;;
    *)       echo "" ;;
  esac
}

dep_names() {
  local b
  for b in $DEP_BATCHES; do batch_deps "$b"; done | tr ' ' '\n' | grep -v '^$'
}
