#!/bin/sh
set -e -x

ROOT=$(dirname $(dirname $(readlink -f $0)))
BROOT=${ROOT}/x86_64
VER=$(cut -d . -f 1,2,3 < ${ROOT}/VERSION)
PKG_VER=$(cut -d . -f 1,2 < ${ROOT}/VERSION)
OS_ARCH=`dpkg --print-architecture`
SYS_NAME=Linux
UTEST=false

# Process arguments

while [ $# -gt 0 ]
do
  case $1 in
    -utest)
      UTEST=true
      shift 1
    ;;
    *)
      shift 1
    ;;
  esac
done

case "${TARGET}" in
  riscv64-oe)
    . /opt/oecore-riscv/environment-setup-riscv64-oe-linux
    RISCV=RISCV64
    TOOLCHAIN=/opt/oecore-riscv/sysroots/x86_64-oesdk-linux/usr/share/cmake/${TARGET}-linux-toolchain.cmake
    SYSROOT=/opt/oecore-riscv/sysroots/${TARGET}-linux
  ;;
  riscv32-oe)
    . /opt/oecore-riscv/environment-setup-riscv32-oe-linux
    RISCV=RISCV32
    TOOLCHAIN=/opt/oecore-riscv/sysroots/x86_64-oesdk-linux/usr/share/cmake/${TARGET}-linux-toolchain.cmake
    SYSROOT=/opt/oecore-riscv/sysroots/${TARGET}-linux
  ;;
  *)
    echo "RISC-V Target not set or invalid"
    exit 1
  ;;
esac

mkdir -p "${BROOT}/release"
cd "${BROOT}/release"
cmake \
  -DCMAKE_TOOLCHAIN_FILE=${TOOLCHAIN} ${RISCV_DEFS} \
  -DCMAKE_BUILD_TYPE="MinSizeRel" \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DLINUX_SYS=${RISCV} \
  -DSYSROOT=${SYSROOT} \
  -DIOT_BUILD_COMPONENTS=ON \
  -DIOT_BUILD_DYNAMIC_LOAD=ON \
  "${ROOT}/src"
make 2>&1 | tee release.log
make package

mkdir -p "${BROOT}/debug"
cd "${BROOT}/debug"
cmake \
  -DCMAKE_TOOLCHAIN_FILE=${TOOLCHAIN} ${RISCV_DEFS} \
  -DCMAKE_BUILD_TYPE="Debug" \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DLINUX_SYS=${RISCV} \
  -DSYSROOT=${SYSROOT} \
  -DIOT_BUILD_COMPONENTS=ON \
  -DIOT_BUILD_DYNAMIC_LOAD=ON \
  "${ROOT}/src"
make 2>&1 | tee debug.log
make package

cd ${BROOT}/release
fpm -s dir -t deb -n iotech-iot-${TARGET}-${PKG_VER}-dev -v "${VER}" \
  --chdir _CPack_Packages/${SYS_NAME}/TGZ/iotech-iot-${PKG_VER}-${VER}_${OS_ARCH} \
  --deb-no-default-config-files --deb-priority "optional" --category "devel" \
  --prefix opt/iotech/sysroots/yocto-${TARGET}/opt/iotech/iot/${PKG_VER} \
  --description "IOT C Framework (Yocto ${TARGET})" \
  --vendor "IOTech" --maintainer "IOTech Support <support@iotechsys.com>" \
  --depends cmake --depends make
rm *.tar.gz

cd ${BROOT}/debug
fpm -s dir -t deb -n iotech-iot-${TARGET}-${PKG_VER}-dbg -v "${VER}" \
  --chdir _CPack_Packages/${SYS_NAME}/TGZ/iotech-iot-dev-${PKG_VER}-${VER}_${OS_ARCH} \
  --deb-no-default-config-files --deb-priority "optional" --category "devel" \
  --prefix opt/iotech/sysroots/yocto-${TARGET}/opt/iotech/iot/${PKG_VER} \
  --description "IOT C Framework (Yocto ${TARGET})" \
  --vendor "IOTech" --maintainer "IOTech Support <support@iotechsys.com>" \
  --depends cmake --depends make
rm *.tar.gz

# Unit tests. These cannot run on the build host, so are run in the target machine of the SDK image
# (riscv-yocto-builder -vm image), which riscv-vm boots under QEMU. The built files are copied to the
# same path in the machine and the results, which the runner writes there, are copied back for Jenkins.

if [ "${UTEST}" = "true" ]
then
  riscv-vm start ${TARGET}
  riscv-vm copy ${BROOT}/release/c
  UTEST_RET=0
  riscv-vm run "cd ${BROOT}/release && c/utests/runner/runner -a -j && c/tests/map/map_test && c/tests/schedule/schedule_test" || UTEST_RET=$?
  riscv-vm run cat ${BROOT}/release/junit-Results.xml > ${BROOT}/release/junit-Results.xml || UTEST_RET=$?
  riscv-vm stop
  exit ${UTEST_RET}
fi
