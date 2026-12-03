# sp2recomp

[English](README.md) · **Tiếng Việt**

<a href="https://recomplauncher.com/game/sp2recomp"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

Bản **Splatoon 2** được biên dịch lại để chạy trực tiếp trên Windows x64,
dùng renderer NVN trên Vulkan. Bản phát hành PC **v1.0.1** sử dụng bản game
**USA v5.5.2** của bạn, có hỗ trợ nhập Octo Expansion tùy chọn.

## Tình trạng

Xem [tình trạng và các lỗi đã biết](docs/STATUS_vi.md). Port vẫn đang thử nghiệm;
chưa xác nhận 60 FPS ổn định hoặc không crash trong mọi màn chơi.

## Chơi game

1. Tải và giải nén [bản Windows x64 v1.0.1](https://github.com/bangmcpe3321/sp2recomp/releases/tag/v1.0.1).
2. Trong RecompLauncher, chọn **Developer → Add a build**, mở thư mục có
   `recomplauncher.json`, rồi chọn **Set Up** với NUP hoặc thư mục game USA v5.5.2.
   XCI/NSP game gốc đã mã hóa cần update v5.5.2 và khóa từ máy Switch của bạn.
   Chọn DLC tùy chọn trong **Add-ons**.
3. Đổi phím tại **Game Settings → Controls**, sau đó nhấn **Play**.

Cần Windows 10 x64, driver Vulkan 1.3, .NET Framework 4.8 và runtime .NET 10 x64.
Dynamic resolution và ultrawide mặc định **tắt**. Xem
[hướng dẫn sử dụng](v552/docs/PORTABLE-WINDOWS.md) để biết điều khiển và giới hạn RAM.

## Bố cục

| Thư mục | Nội dung |
| --- | --- |
| `v552/` | Source runtime/recompiler hiện tại và công cụ đóng gói Windows |
| `docs/` | Tình trạng hiện tại, ghi chú phát hành và lịch sử phát triển |
| `doc/` | Tài liệu nghiên cứu game và nền tảng |
| `port/` | Phần dựng lại engine và kiểm tra trước đây |
| `tools/` | Công cụ phân tích, bản vá runtime và launcher độc lập trước đây |

Không commit dữ liệu game, khóa, save, C++ sinh từ game, cache hoặc sản phẩm build.

## Build

Xem [cách build và đóng gói](v552/README.md). Bản này dùng
`sp2recomp-RecompLauncher.exe` riêng; launcher độc lập đang cài vẫn giữ nguyên
file thực thi và cấu hình riêng.

## PC thử nghiệm

Đây là máy phát triển, chưa phải cấu hình tối thiểu đã xác nhận.

| Thành phần | Cấu hình |
| --- | --- |
| CPU | AMD Ryzen 5 5600H, 6 nhân / 12 luồng |
| GPU | NVIDIA GeForce RTX 3060 Laptop GPU, 6 GB VRAM |
| GPU tích hợp | AMD Radeon Graphics |
| RAM | 16 GiB, sử dụng được khoảng 15,4 GiB |
| Hệ điều hành | Windows 10 IoT Enterprise LTSC, build 19044, x64 |
| Driver NVIDIA | 617.42 |

## Giấy phép và đóng góp

Bạn cần bản game tự dump. Không cung cấp dữ liệu game, khóa hoặc save. Dự án
không liên kết với Nintendo. Xem [MIT](LICENSE),
[giấy phép upstream](v552/LICENSE-Wonder-MIT) và
[ghi nhận đóng góp](docs/README-history.md#contributors). Artwork của launcher
không thuộc giấy phép source.
