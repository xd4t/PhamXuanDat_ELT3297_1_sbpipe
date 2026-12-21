# sbpipe - Mini-project ELT3297

Driver ký tự `sbpipe.ko` cho bài tập lớn môn Lập trình điều khiển thiết bị Linux (ELT3297). Module được phát triển từ ví dụ `simplebuf` (`step12.c`), tạo hai thiết bị độc lập là `/dev/sbpipe0` và `/dev/sbpipe1` hoạt động theo kiểu pipe trong bộ nhớ.

Mỗi thiết bị có ring buffer riêng, khóa `mutex` và hàng đợi chờ `readq`/`writeq`, hỗ trợ `read`/`write` ở cả chế độ blocking và `O_NONBLOCK`, `poll()`, ghi nguyên tử với kích thước tối đa 64 byte và báo EOF khi không còn writer nào mở thiết bị. Dung lượng bộ đệm được cấu hình qua tham số module `capacity` (mặc định 4096 byte, giới hạn từ 64 đến 16777216 byte), ngoài ra có tham số `trace=1` để in log debug qua `dmesg`.

## Cấu trúc thư mục

```text
.
├── driver/
│   ├── sbpipe.c        # Mã nguồn kernel module
│   └── Makefile        # Makefile biên dịch module (bản thường và fault-nolock)
├── tests/
│   ├── test_sbpipe.c   # Bộ test C gồm 16 test case (chức năng, đồng bộ, stress)
│   └── Makefile
├── scripts/
│   └── run_tests.sh    # Script tự động build, nạp module, chạy test và kiểm tra dmesg
└── README.md
```

## Yêu cầu môi trường

- Hệ điều hành: Ubuntu x86-64, kernel Linux 7.0 (hoặc Linux 6.x trở lên).
- CPU: tối thiểu 2 vCPU (`nproc >= 2`) để kiểm thử tranh chấp đa luồng thực tế.
- Gói cài đặt cần có: `build-essential` và `linux-headers-$(uname -r)`.

Cài nhanh các gói cần thiết trên Ubuntu:

```bash
sudo apt update
sudo apt install -y build-essential linux-headers-$(uname -r)
```

## Biên dịch và nạp module

Biên dịch driver:

```bash
make -C driver
```

Nạp module với tham số mặc định (`capacity=4096`):

```bash
sudo insmod driver/sbpipe.ko
```

Hoặc nạp với dung lượng bộ đệm tùy chỉnh và bật log:

```bash
sudo insmod driver/sbpipe.ko capacity=8192 trace=1
```

Kiểm tra node thiết bị và log kernel:

```bash
ls -l /dev/sbpipe0 /dev/sbpipe1
dmesg | tail -n 10
```

Thử ghi và đọc nhanh:

```bash
sudo sh -c 'printf "hello sbpipe\n" > /dev/sbpipe0'
sudo cat /dev/sbpipe0
```

Gỡ module sau khi đóng hết file descriptor đang mở:

```bash
sudo rmmod sbpipe
```

Dọn file biên dịch:

```bash
make -C driver clean
```

## Chạy bộ kiểm thử

Chạy toàn bộ 16 test case (gồm kiểm tra tạo thiết bị, tham số `capacity`, FIFO, blocking/EOF, ghi nguyên tử <= 64 byte, `O_NONBLOCK`, `-EFAULT`, `poll()`, `rmmod`, stress test 4W+4R trong 60 giây và kiểm tra `dmesg`):

```bash
sudo bash scripts/run_tests.sh
```

Chạy kiểm thử tiêm lỗi bỏ khóa mutex (`-DSBPIPE_BUG_NOLOCK`) để xác nhận bộ test phát hiện được lỗi tranh chấp dữ liệu:

```bash
sudo bash scripts/run_tests.sh --fault-test
```

Kết quả log của mỗi lần chạy được lưu tự động trong thư mục `logs/`.
