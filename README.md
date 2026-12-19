# sbpipe — Linux Character Device Driver

Bài tập lớn học phần Lập trình điều khiển thiết bị (ELT3297 2) — Trường Đại học Công nghệ, ĐHQGHN.  
Sinh viên thực hiện: Tạ Đức Mạnh (23020840 — K68E-CE2).

## Cấu trúc thư mục
- `sbpipe.c`: Character device driver tự tạo /dev/sbpipe0 và /dev/sbpipe1 (ring buffer, `mutex`, `wait_queue`, `poll`, `stream_open`, tham số `capacity` mặc định 4096 byte, giới hạn [64, 16 MiB]).
- `Makefile`: Biên dịch sbpipe.ko (bản chuẩn và bản bỏ lock `BUG_NOLOCK=1`).
- `tests/test_sbpipe.c`: Bộ test C (pthreads) cho TC01–TC13 và stress test TC15 (4W x 4R, khung 64 byte kèm checksum FNV-1a).
- `run_tests.sh`: Script tự động build, nạp module, chạy TC01–TC16 / TC02b, kiểm tra dmesg và hỗ trợ `--buggy`.

## Môi trường đã kiểm thử
- Ubuntu 26.04.1 LTS (VirtualBox), kernel 7.0.0-48-generic (x86_64, CONFIG_SMP=y)
- 4 vCPU, 8 GiB RAM
- GCC 15.2.0 (Ubuntu 15.2.0-16ubuntu1), GNU Make 4.4.1, linux-headers-7.0.0-48-generic

## Biên dịch và nạp module
```bash
make
make test
sudo insmod ./sbpipe.ko capacity=4096
sudo rmmod sbpipe
make clean
```

## Chạy kiểm thử tự động
```bash
chmod +x run_tests.sh
sudo ./run_tests.sh
sudo ./run_tests.sh --buggy
sudo dmesg | grep 'sbpipe:' | tail -n 10
```

## Tóm tắt kết quả chạy cuối
- Bản chuẩn (`sudo ./run_tests.sh`): mã thoát 0, toàn bộ TC01–TC16 và TC02b đạt (dmesg sạch, không có `Oops`/`BUG`/`WARNING`).
  - TC15 (`capacity=4096`, 60 s): `14.923.355` frame (`955.094.720` byte), `lost=dup=corrupt=short_io=bad_id=0`.
  - `TC02b` (`capacity=512`, 3 s): `379.381` frame (`24.280.384` byte), 0 lỗi.
- Bản bỏ lock (`sudo ./run_tests.sh --buggy`): TC15 treo quá timeout 20 s (`rc=124`); dmesg khi rmmod ghi nhận `head=1344 tail=128 count=18446744073533844544 cap=4096 writers=0` (tràn ngược size_t, phá vỡ bất biến ring buffer).

> Ghi chú: `sbpipe.c` và `test_sbpipe.c` biên dịch không phát sinh cảnh báo mã nguồn (`test_sbpipe.c` bật `-Wall -Wextra -Werror`); hai dòng warning của Kbuild xuất phát từ khác biệt chuỗi tên lệnh compiler (gcc so với x86_64-linux-gnu-gcc, cùng bản 15.2.0) và thiếu pahole tương thích/`vmlinux` để sinh BTF.
