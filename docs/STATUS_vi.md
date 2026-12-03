# Tình trạng — sp2recomp v1.0.3

Cập nhật 04/12/2026. **v1.0.3 là số bản phát hành PC; game cần dùng là USA v5.5.2.**

Manifest đã mở được luồng Game → Add-ons trong RecompLauncher beta.70. Có 20
action bàn phím/chuột; cấu hình lưu tại `recompdata/controls.json` và được đọc khi
chạy. Cả 59 kiểm tra input offline đạt, gồm environment thực tế của tiến trình
fixture, migration XML và dữ liệu không hợp lệ. Kiểm tra đổi phím trực tiếp trong
UI chưa được tính là hoàn tất. Setup NUP tổng hợp, dựng lại từ dữ liệu đã giữ và
khôi phục sau input lỗi đạt; không khởi động game trong lúc chuẩn bị release.

Play tự chạy precompile shader trước khi vào game khi cần. Cả 55 kiểm tra luồng
khởi động đạt; mẫu archive thật đã biên dịch và xác minh 282 shader, lần chạy sau
tái sử dụng cache. Hủy precompile sẽ không khởi động game. Chưa xác minh bao phủ
toàn bộ shader của game.

Precompile dùng tối đa 16 shader mỗi tiến trình, giới hạn 16 MiB input mỗi batch.
Mỗi shader vẫn được xác minh riêng; shader lỗi được thử lại riêng. Benchmark
192 shader với 6 worker giảm từ trung bình 13,65 giây xuống 4,17 giây; output
SPIR-V và resources giống hệt. Đây không phải số đo FPS trong game.

Dynamic resolution và ultrawide mặc định tắt. Guard vẫn là 10 GiB private commit
và tối thiểu 2 GiB RAM hệ thống trống. Chưa xác nhận 60 FPS ổn định, hết stutter
hoặc mọi màn không crash. Lỗi mesh-pool và terrain Octo bị đục vẫn chưa giải quyết.
Một lần thử Octo trước đây đạt 7,74 GiB private RAM; không coi đó là trần cho mọi
màn. Bản hotfix đã kiểm tra import XCI USA + update v5.5.2 + cả hai DLC bằng ticket
đi kèm; xác minh cả hai module đạt. Thêm 28 kiểm tra ticket/import offline đạt.

Xem [tình trạng đầy đủ](STATUS.md), [xác minh release](releases/v1.0.3-validation.json)
và [lịch sử cũ](README-history_vi.md). Linux/Proton/Steam Deck/macOS và chơi mạng
chưa được xác minh. Bản ZIP không chứa dữ liệu game đã trích xuất, khóa, save,
cache, log hoặc cấu hình cá nhân.

Cửa sổ khởi động hiển thị xuyên suốt quá trình kiểm tra asset, biên dịch shader,
xác minh cache và chờ cửa sổ game. Có số file đã kiểm tra, thời gian đã chờ và
nút Hủy. Tối ưu giảm truy vấn filesystem lặp lại; vẫn kiểm tra header SPIR-V.
Chưa đo thời gian khởi động HDD khi cache chưa nằm trong RAM.

Play thông thường dùng bản ghi hoàn tất nhỏ, không mở từng file shader. Muốn
kiểm tra đầy đủ, đóng game và chạy Verify Repair.cmd; thao tác Open Verify /
Repair trong RecompLauncher mở thư mục chứa shortcut. Shader hỏng được giữ
trong cache/shader-repair rồi biên dịch lại. Chế độ này không khởi động game.
Sau khi tự sửa asset game bên ngoài launcher, hãy chạy kiểm tra thủ công.
