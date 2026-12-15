#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
command -v qemu-system-x86_64 >/dev/null || {
    echo "Missing qemu-system-x86_64; install qemu-system-x86 to run smoke tests." >&2
    exit 1
}
command -v swtpm >/dev/null || {
    echo "Missing swtpm; install swtpm to run TPM smoke tests." >&2
    exit 1
}
work=${WORK:?Expected build directory}
mkdir -p "$work/smoke"
gcc -Wall -Wextra -Werror tests/fixture.c -o "$work/smoke/fixture"
"$work/smoke/fixture" > "$work/smoke/vpd.bin"
printf 'bad' > "$work/smoke/bad.bin"
printf '%025d' 0 > "$work/smoke/malformed.bin"
gcc -m32 -ffreestanding -fno-pie -fno-stack-protector -Wall -Wextra -Werror \
    -Os -c tests/guest.c -o "$work/smoke/guest.o"
gcc -m32 -c tests/guest.S -o "$work/smoke/entry.o"
ld -m elf_i386 -T tests/guest.ld "$work/smoke/entry.o" \
    "$work/smoke/guest.o" -o "$work/smoke/guest.elf"

run_guest() {
    local name=$1 expected=$2 machine=$3
    shift 3
    local status=0
    timeout --kill-after=2s 20s qemu-system-x86_64 \
        -machine "$machine",accel=tcg -m 128 -smp 1 \
        -display none -serial none -monitor none -nic none -no-reboot \
        -bios "$work/bios-vpd.bin" -kernel "$work/smoke/guest.elf" \
        -append "vpd=$expected" \
        -device isa-debug-exit,iobase=0xf4,iosize=4 \
        -debugcon "file:$work/smoke/$name.log" \
        -chardev "file,id=bioslog,path=$work/smoke/$name-bios.log" \
        -device isa-debugcon,iobase=0x402,chardev=bioslog \
        "$@" || status=$?
    if [[ $expected == panic-* ]]; then
        [[ $status == 124 ]]
        if [[ $expected == panic-size ]]; then
            grep -F 'Certificate VPD: invalid fw_cfg size' "$work/smoke/$name-bios.log"
        else
            grep -F 'Certificate VPD: malformed certificate container' "$work/smoke/$name-bios.log"
        fi
        ! grep -q 'GUEST PASS' "$work/smoke/$name.log"
    else
        if [[ $status != 33 ]] || ! grep -q 'GUEST PASS' "$work/smoke/$name.log"; then
            cat "$work/smoke/$name.log" "$work/smoke/$name-bios.log" >&2
            echo "QEMU diagnostic $name failed (exit $status)" >&2
            return 1
        fi
    fi
    echo "PASS: QEMU TCG $name ($machine)"
}
run_guest absent 0 q35
run_guest absent-pc 0 pc
run_guest certificate-q35 1 q35 \
    -fw_cfg "name=opt/seabios/cert-vpd,file=$work/smoke/vpd.bin"
run_guest certificate-pc 1 pc \
    -fw_cfg "name=opt/seabios/cert-vpd,file=$work/smoke/vpd.bin"
run_guest invalid-size panic-size q35 \
    -fw_cfg "name=opt/seabios/cert-vpd,file=$work/smoke/bad.bin"
run_guest malformed panic-container q35 \
    -fw_cfg "name=opt/seabios/cert-vpd,file=$work/smoke/malformed.bin"

# Print the TPM2_PCR_Extend commands for PCR1 of a boot with a TPM, which
# SeaBIOS sends for the SMBIOS tables and the separator. UUID is one hex digit.
pcr1_extends() {
    local bios=$1 name=$2 sku=$3 serial=$4 cpus=$5 memory=$6 uuid=$7
    local directory="$work/smoke/tpm-$name" status=0
    rm -rf -- "$directory"
    mkdir -p "$directory"
    timeout --kill-after=2s 30s swtpm socket --tpm2 --tpmstate "dir=$directory" \
        --flags startup-clear --terminate --ctrl "type=unixio,path=$directory/sock" \
        --log "file=$directory/swtpm.log,level=20" &
    local swtpm=$!
    for _ in {1..50}; do
        [[ -S $directory/sock ]] && break
        sleep 0.1
    done
    [[ -S $directory/sock ]] || {
        kill "$swtpm" 2>/dev/null || true
        echo "QEMU TPM diagnostic $name: swtpm did not start" >&2
        return 1
    }
    timeout --kill-after=2s 20s qemu-system-x86_64 \
        -machine q35,accel=tcg -m "$memory" -smp "$cpus" \
        -display none -serial none -monitor none -nic none -no-reboot \
        -bios "$work/$bios" -kernel "$work/smoke/guest.elf" -append vpd=0 \
        -device isa-debug-exit,iobase=0xf4,iosize=4 \
        -debugcon "file:$directory/guest.log" \
        -chardev "file,id=bioslog,path=$directory/bios.log" \
        -device isa-debugcon,iobase=0x402,chardev=bioslog \
        -smbios "type=1,manufacturer=Example,product=Example,sku=$sku,serial=$serial" \
        -uuid "00000000-0000-4000-8000-00000000000$uuid" \
        -chardev "socket,id=tpm,path=$directory/sock" \
        -tpmdev emulator,id=tpm,chardev=tpm -device tpm-tis,tpmdev=tpm || status=$?
    wait "$swtpm" || true
    if [[ $status != 33 ]] || ! grep -q 'GUEST PASS' "$directory/guest.log" ||
        grep -F 'SMBIOS tables unnormalized' "$directory/bios.log" >&2; then
        cat "$directory/guest.log" "$directory/bios.log" >&2
        echo "QEMU TPM diagnostic $name failed (exit $status)" >&2
        return 1
    fi
    awk 'function flush() { if (substr(command, 13, 16) == "0000018200000001") print command
                            command = "" }
         /SWTPM_IO_Read:/ { flush(); reading = 1; next }
         reading && /^ [0-9A-F][0-9A-F]( |$)/ { gsub(/ /, ""); command = command $0; next }
         { flush(); reading = 0 }
         END { flush() }' "$directory/swtpm.log" > "$directory/pcr1"
    [[ $(wc -l < "$directory/pcr1") == 2 ]] ||
        { echo "QEMU TPM diagnostic $name: expected two PCR1 extends" >&2; return 1; }
    cat "$directory/pcr1"
}
for bios in bios-vpd.bin bios-vpd-normalized-smbios.bin; do
    golden=$(pcr1_extends "$bios" "$bios-golden" model-a SN-0001 1 128 1)
    clone=$(pcr1_extends "$bios" "$bios-clone" model-a SN-0002 2 256 2)
    model=$(pcr1_extends "$bios" "$bios-model" model-b SN-0001 1 128 1)
    [[ $golden != "$model" ]] ||
        { echo "$bios: PCR1 does not measure the SKU" >&2; exit 1; }
    if [[ $bios == bios-vpd.bin ]]; then
        [[ $golden != "$clone" ]] ||
            { echo "$bios: PCR1 does not measure the serial, CPUs and memory" >&2; exit 1; }
    else
        [[ $golden == "$clone" ]] ||
            { echo "$bios: PCR1 measures the serial, CPUs or memory" >&2; exit 1; }
    fi
    echo "PASS: $bios PCR1 measurement"
done
