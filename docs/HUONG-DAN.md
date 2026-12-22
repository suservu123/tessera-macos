# Hướng dẫn chơi game Steam bằng Tessera-macos (tiếng Việt)

Tessera-macos (**DirectX / Vulkan → Metal 4**) là **một** Steam tool duy nhất, tự nhận game dùng API nào rồi chọn đường chạy:

| Game dùng | Chạy bằng |
|---|---|
| Direct3D 12 | lớp D3D12 → Metal 4 của dự án (MetalFX + DXM-SR, frame gen ANR) |
| Direct3D 10 / 11 | lớp `d3d11-d3d10` → Metal 4 của dự án (`-dxm-d3d11-metal3` để về Metal 3) |
| Vulkan | KosmicKrisp (Vulkan → Metal, có sẵn trong Protium) |
| Direct3D 8 / 9 | `mtld3d` → Metal 4 của dự án (`-dxm-mtld3d-metal3` về Metal 3, `-dxm-no-mtld3d` về WineD3D-Vulkan/OpenGL) |
| OpenGL | wined3d của Wine |

Trong Steam chọn **Tessera-macos (D3D12 / D3D11 / Vulkan -> Metal)** ở mục Compatibility. Muốn ép một đường thì thêm
`-dxm-api=dx12`, `dx11`, `vulkan` hoặc `dx9`. Nếu game D3D12 thoát ngay trong 30 giây đầu, lần sau tool tự chuyển sang
D3D11 (thêm `-dxm-api=auto` để thử lại D3D12). Chip M1 đến M5/M6 đều được nhận; mới thử thật trên M1 Pro. Tài liệu kỹ thuật đầy đủ (tiếng Anh): [README.md](../README.md).

## ① Cài vào Steam (làm một lần)

Mở **Terminal** và chạy lần lượt (cần có sẵn Protium, Metal Shader Converter và llvm-mingw, xem
mục *Requirements* trong [README](../README.md)):

```bash
git clone https://github.com/suservu123/tessera-macos.git ~/tessera-macos && cd ~/tessera-macos
tools/fetch_deps.sh                 # tải mã nguồn DirectX-Headers và DXC
# build DXC một lần (khoảng 4 phút): xem bước 2 mục "Building" trong README
make -f x64.mk install              # build Tessera-macos, cài vào bản sao runtime của Protium
tools/install.sh                    # cài 1 lần bấm: runtime, công cụ Steam, bật Steam Play (qua NotProton: bấm Install trong cửa sổ của nó, không cần CrossOver), chặn Steam tự cập nhật
```

Hoặc bấm đúp **`Install Tessera.command`** trong Finder. Sau bước này game không cần `Protium.app` nữa.
Muốn cho Steam cập nhật lại: `tools/install.sh --allow-steam-updates`.

**Gỡ cài đặt:** bấm đúp **`Uninstall Tessera.command`** (hoặc `tools/uninstall.sh`). Steam được trả lại như cũ,
save game vẫn giữ. Thêm `--all` để xoá luôn cả thư mục runtime và save (có hỏi trước).

Sau đó trong **Steam**:

1. **Thoát Steam hẳn** rồi mở lại để Steam nhận công cụ mới.
2. Chuột phải vào game → **Properties…** → **Compatibility**.
3. Tích **Force the use of a specific Steam Play compatibility tool**.
4. Chọn **`Tessera-macos (D3D12 / D3D11 / Vulkan -> Metal)`**.
5. Bấm **Play**. Lần đầu tải lâu (vài phút) vì phải dịch shader; các lần sau nhanh.

Công cụ thứ hai **`d3d12-metal-dx11`** chạy cố định đường Direct3D 11/10 → Metal 4 (`d3d11-d3d10`). Chỉ cần dùng nếu muốn ép D3D11 cho game không tự nhận đúng.

## ② Dán vào ô Launch Options của Steam

Vào **Properties… → General → Launch Options**. Steam trên Mac không nhận kiểu
`TÊN=giá_trị %command%`, nên dùng các flag `-dxm-…` đặt **sau** `%command%`:

| Bạn muốn… | Dán vào Launch Options |
|---|---|
| **Mặc định:** Nanite bật (giả lập trên M1), upscale MetalFX bật | *(để trống)* |
| Thêm fps khi bật Nanite (bóng CSM nhẹ hơn) | `%command% -dxm-fast-shadows` |
| **Game bị treo lúc tải** (Nanite giả lập còn thử nghiệm) | `%command% -dxm-no-nanite` |
| Hiện HUD tối giản (API + số `shader tasks`, `CPU usage` / `GPU usage` % + W; chỉ hiện DXM-SR/FG/HDR khi bật) | `%command% -dxm-hud` |
| Hiện HUD tối ưu đầy đủ (thêm shader, MHz, passes/draws/barriers, Submit CPU, 1% Low, VRAM, nhiệt) | `%command% -dxm-hud-opt` |
| Tắt hook DLSS → MetalFX / ANR (FSR và XeSS luôn chạy DLL gốc của game) | `%command% -dxm-no-dlss` |
| **Game không có frame gen** (như Elden Ring): bật frame gen ANR | `%command% -dxm-fg` |
| **Game không có upscale**: chọn độ phân giải thấp hơn trong game, MetalFX phóng lên cho nét | `%command% -dxm-upscale` |
| Ánh sáng mềm, tự nhiên hơn (Lumen bản nhẹ, chậm hơn ~10%) | `%command% -dxm-lumen` |
| Tắt HDR (mặc định game được đề nghị HDR trên màn hình XDR) | `%command% -dxm-no-hdr` |
| Ghi log hiệu năng để báo lỗi | `%command% -dxm-hud -dxm-profile` |
| Xem trước các flag làm gì mà không mở game | `%command% -dxm-nanite -dxm-print` (kết quả ở `~/projects/protium-release/logs/steam-tool.log`) |

**Upscale & Frame generation:** chọn **DLSS** và **DLSS Frame Generation** trong menu đồ hoạ của game.
Tessera-macos sẽ thực hiện upscale bằng MetalFX + DXM-SR và frame generation bằng ANR (FSR và XeSS của game
chạy nguyên bản bằng DLL gốc). Bấm **Option + G** hoặc **F9** để đổi 2x ↔ 3x; lần mở game sau
sẽ vào lại đúng chế độ đã chọn (mỗi game nhớ riêng).

Có thể kết hợp nhiều flag, ví dụ `%command% -dxm-fast-shadows -dxm-hud -dxm-lumen`. Muốn quay về
mặc định thì xoá trống ô Launch Options.

## Game đã thử (MacBook Pro M1 Pro 16 GB)

### Direct3D 12 → Metal 4

| Game | Kết quả |
|---|---|
| **Clair Obscur: Expedition 33** (`1903340`) | Chơi được (`0` lỗi GPU). `16.80 fps` Native AA (`1728×1117`, `+22.8%`); bật DLSS/`DXM-SR Next`: **32–38 fps** gốc; bật **ANR 2x / 3x**: **~57 / 77–99 fps** hiển thị. Đã vá 4 điểm nghẽn lớn: **(1)** `pacing_heavy_gpu()` tự nâng `MAX_FRAME_LATENCY 1→2` + `cb_batch_limit=1` + tắt `EARLY_KICK` khi `<33 fps` để hết bong bóng rảnh GPU; **(2)** patch Wine `0027`–`0028` sửa lỗi thrash cache `thcache` (nâng `64→512` slot) & gộp đổi priority phía client; **(3)** patch `0029` lọc spam báo cáo DualSense Edge 1000 Hz khi rảnh (`~217k` RPC/30 s); **(4)** gỡ trần `StreamingPoolSize=256/1500` cũ và thêm `MTLTextureViewPool` (lưu ý ở cảnh Native Epic nặng `~128k–137k` `ExecuteIndirect`/2 s, chu kỳ submit RHI của UE5.4 vẫn có thể giữ GPU ở `~79–87%` ở `20–22 fps`). |
| **Lies of P** (`1627720`) | Chơi được (`0` lỗi GPU). Native `1728×1080` High (`+85.8%`): **33.3 fps** không giới hạn / khóa **30.0 fps** mượt tuyệt đối (`sd 0.00 ms`); bật Frame Gen: **48–58+ fps**. |
| **Cyberpunk 2077** (`1091500`) | Chơi được (`0` lỗi GPU). `1728×1117` DLSS Quality (`DXM-SR Next`): **~30–40 fps** gốc → **~56+ fps (`2x`) / 75+ fps (`3x`)** qua `nvngx.dll` + `nvapi64.dll`; FSR và XeSS chạy DLL gốc. |
| **ELDEN RING** (`1245620`) | Chơi được (`0` lỗi GPU). Native `1728×1117` Limgrave: **33.5–34.4 fps** (`+25%`); `-dxm-upscale`: **36.8+ fps**; `-dxm-fg`: **56.8 (`2x`) / 79.6+ fps (`3x`)**. Chơi offline hoặc thêm `-dxm-linux` cho EAC Linux. |
| **Stellar Blade** (`3489700`) | Chơi được (`0` lỗi GPU, tự né lỗi địa chỉ Denuvo). Eidos 7 Beach Native AA `1728×1117`: **23.1–23.6 fps** (`+69–73%`); tăng mượt khi bật DLSS/MetalFX hoặc ANR FG. |
| **Black Myth: Wukong** (`2358720`) | Chơi được (`0` lỗi GPU, tự xử lý PE cố định `707.8 MB` bằng patch `0024` + tự bật `mscoree.dll` cho USharp + chống tràn stack/LMDB khi biên dịch `65k` PSO). Native `1728×1117` Low không FG: **17.7–18.3 fps** (`1% Low 16 fps`, giảm **34.8%** frametime trung bình, giảm **53.6%** CPU submit; `76 fps` Main Menu); mượt hơn khi bật DLSS/MetalFX + ANR FG. |
| **The Witcher 3: Wild Hunt (Next-Gen)** (`292030`) | Chơi được (`0` lỗi GPU, bản Steam Patch 5.0 chỉ có DX12). Hỗ trợ đầy đủ **NVIDIA HairWorks** (tóc hiển thị đầy đủ, không lỗi qua `VS+HS+DS+GS+PS`, RGB32 typed buffer và Stream Output), **nhưng khuyến nghị KHÔNG nên bật NVIDIA HairWorks dù có thể bật được** vì giả lập tessellation + geometry shader trên Apple Silicon tốn thêm `~54 ms/frame` (giảm gần một nửa FPS: **`16.8 fps`** tắt HairWorks → **`8.6 fps`** bật HairWorks All ở `1728×1117` Ultra+ Native DLAA). Nên tắt HairWorks và chọn DLSS Quality/Balanced để chơi mượt. |
| **Control Ultimate Edition** (`870780`) | Chơi mượt (`0` lỗi GPU, tự bỏ qua launcher `.NET` vào thẳng `Control_DX12.exe` và tự đặt `FEX_DISKCACHEANONCACHING=0` né crash JIT). `1728×1117` FBC Lobby Native AA + HDR scRGB: **`40.5–46.0 fps`** (**1% Low `34 fps`**, GPU `99–100%`, `+15–25%`); muốn FPS gốc cao nhất (SDR) có thể truyền `-dxm-api=dx11` (`50.7 fps`). |
| **Red Dead Redemption 2** (`1174180`) | Chơi mượt (`0` lỗi GPU trên cả DX12 và Vulkan; tự chọn **DX12** mặc định, đồng bộ `<API>` trong `system.xml`, tự bật `WINE_YIELD_COALESCE=1` và giới hạn `SocialClubHelper.exe` ở `4 FPS`). **DX12 Native (`1728×1117`, toàn bộ Medium, ngoài trời):** **`30 fps`**. Cảnh 3D Story Mode (`SRDR30015` Colter cabin, `1280×720`, Ultra textures, VSync Off): **DX12 Native (`d3d12mtl` Metal 4 + 4 nâng cấp lõi Phase 2)** đạt **`37.6–39.3 fps`** (đỉnh **`39.6 fps`**, GPU **`24.3–25.6 ms`** ở `98–100%` GPU, **`HDR10`**, `3.53–3.56 GB` Metal 4 / `7.92–8.04 GB` RAM, `+90%` so với ban đầu) và **DLSS Quality → MetalFX (`DXM-SR`)** đạt **`37.0–37.3 fps`** (`7.98 GB` RAM); **Vulkan (`-dxm-api=vulkan`, `1280×720`)** đạt **`22.7–23.0 fps`** (SDR, `10.13 GB` RAM, `+43%`). **Khuyến nghị dùng DX12 mặc định** (nhanh hơn Vulkan **`+68%` FPS**, nhẹ hơn **`~2.1 GB` RAM**, có HDR10 & DLSS → MetalFX). |

### Direct3D 11 & Direct3D 9 → Metal 4

| Game | Kết quả |
|---|---|
| **Batman: Arkham Knight** (`208650`) | Chơi mượt (`0` lỗi GPU, qua `d3d11-d3d10`). Benchmark `1728×1117` Fullscreen **Max Settings** (High LOD/Shadow/Texture, 16× Aniso, AA/Motion Blur/CA/Film Grain On) + bật 2 hiệu ứng NVIDIA GameWorks cuối (**Enhanced Rain: On**, **Enhanced Light Shafts: On**, tắt V-Sync, trần 90 FPS): **`57.11 fps` trung bình** (`Min 35.71`, `Max 90.43` chạm trần 90, `99%` `33.5 ms`, `0` shader biên dịch mới, `7.48 GB` RAM peak, `thermal = 0`). Hai hiệu ứng *Interactive Smoke/Fog* và *Interactive Paper Debris* cần NVIDIA PhysX CUDA nên giữ Off. |
| **Devil May Cry 5** (`601150`) | Chơi rất mượt (`0` lỗi GPU, tự động định tuyến sang D3D11 → Metal 4 + giữ `TargetPlatform=DirectX11`, `UseOptimizeShader=Enable`, toàn bộ đồ hoạ **`HIGHEST`** + `Anisotropic16`). Gameplay 3D thực tế (Prologue — Qliphoth, Nero, `1734×1129`): **`88.8–103.1 fps`** ổn định (**`99%` GPU**, `9.61–11.12 ms/f` GPU, chỉ `2.24–2.49 ms/f` pure CPU encode, **`0`** giật >50 ms ở cửa sổ ổn định, `6.40 GB` RAM, `thermal = 0`); menu **`117.2–119.8 fps`** (`p99 10.5 ms`). |
| **Grim Dawn** (`219990`) | Chơi mượt (`0` lỗi GPU, tự nhận D3D11 qua DLL cùng thư mục, tự thêm `/x64` tránh crash `0xc0000005` sai CWD và tự bật đa luồng trong `options.txt`, giữ `High/Ultra`). **D3D11 (`winemetal.so` Metal 4):** **`118.3 fps`** (`0` giật >50 ms ổn định, GPU `4.32–4.84 ms/f`, `975 MB` RAM / `0 MB` nén). **D3D9 (`mtld3d.so` Metal 4, `-dxm-api=dx9 /d3d9`):** khoá cứng **`120.0 fps`** ở **`173k draws/s`**, giảm **`11.6%` CPU** (`118.1% → 104.4%`, tiết kiệm `1.0 ms` CPU/frame), `1.12–1.20 GB` RAM / `0 MB` nén. |

## Tuỳ chọn (file `d3d12-metal.conf`)

File: `~/Library/Application Support/Steam/compatibilitytools.d/d3d12-metal/d3d12-metal.conf`.
Mỗi dòng một tuỳ chọn dạng `TÊN=giá_trị`. File được giữ nguyên khi cài lại công cụ.

| Tuỳ chọn | Tác dụng |
|---|---|
| `D3D12METAL_DLSS=1` | **Bật mặc định.** Chặn DLSS (`nvngx.dll`) của game sang **MetalFX + DXM-SR** và **ANR Frame Generation** của Apple/Tessera. FSR và XeSS gốc của game không bị can thiệp. |
| `D3D12METAL_NANITE=1` | **Bật mặc định.** Nanite cho game UE5 (giả lập atomic 64-bit trên M1). Hình đầy đủ hơn ở cảnh nhiều cây (17.5 fps thay vì 13), Lỗi crash khi xoay camera ở Expedition 33 đã được chặn (xoay liên tục 15 phút không thoát). Nếu game vẫn treo lúc tải, dùng `-dxm-no-nanite`. |
| `D3D12METAL_FAST_SHADOWS=1` | Bóng đổ CSM nhẹ hơn. Nên đi kèm Nanite. Không có Nanite thì chỉ nhanh hơn ~6% và mất một số bóng. |
| `D3D12METAL_LUMEN=1` | Lumen bản nhẹ thay GI màn hình: ánh sáng mềm hơn, chậm hơn khoảng 10%. |
| `D3D12METAL_HUD=1` | Hiện HUD hiệu năng của Metal (fps, thời gian GPU, bộ nhớ). |
| `D3D12METAL_RETINA=1` | Cho game độ phân giải Retina thật (nhiều gấp 4 lần pixel, chậm hơn nhiều). |
| `export D3D12MTL_RAM_PERCENT=70` | Giới hạn bộ nhớ đồ hoạ theo % RAM (mặc định tắt; bật có thể làm Unreal chậm đi nhiều). |

## Bật/tắt tính năng ngay trong Steam (Launch Options)

Steam trên Mac không nhận kiểu `TÊN=giá_trị %command%`, nhưng nhận được tham số đặt **sau**
`%command%`. Công cụ hiểu các flag bắt đầu bằng `-dxm-`. Chúng chỉ có tác dụng cho lần chạy đó,
được ưu tiên hơn `d3d12-metal.conf`, và được bỏ đi trước khi chạy game.

Cách dùng: chuột phải vào game → **Properties** → **General** → **Launch Options**, gõ ví dụ:

```
%command% -dxm-nanite -dxm-fast-shadows -dxm-hud
```

| Flag | Tác dụng |
|---|---|
| `-dxm-dlss` / `-dxm-no-dlss` | Bật (mặc định)/tắt hook DLSS → MetalFX + ANR FG (`nvngx.dll`) |
| `-dxm-no-sharpen` / `-dxm-sharpen=N` | Game Unreal: làm nét sau upscale. Mặc định 0 khi có DXM-SR (DXM-SR đã làm nét), 0.5 khi tắt DXM-SR |
| `-dxm-no-nn` | Tắt mạng CNN tự huấn luyện (v5), chỉ giữ v4 (nhanh hơn ~2–3 %, kém nét hơn) |
| `-dxm-no-sr` / `-dxm-sr-crisp=N` | Tắt DXM-SR (lớp làm nét sau MetalFX) / chỉnh độ nét của nó (mặc định 0.5) |
| `-dxm-vendor-amd` | Báo GPU AMD; tên hồ sơ cài đặt được đổi theo nên cài đặt không bị reset |
| `-dxm-nanite` / `-dxm-no-nanite` | Bật (mặc định)/tắt Nanite (UE5; M1/M2 giả lập atomic 64-bit) |
| `-dxm-fast-shadows` / `-dxm-no-fast-shadows` | Bóng đổ CSM / virtual shadow maps (UE5, mặc định) |
| `-dxm-lumen` / `-dxm-no-lumen` | Lumen bản nhẹ thay GI màn hình (ánh sáng mềm hơn, chậm hơn ~10%) |
| `-dxm-foliage=0.5` | Giảm mật độ cỏ cây của game UE5 (mặc định 1). E33 ở Native: +11 % |
| `-dxm-nanite-edge=N` | `r.Nanite.MaxPixelsPerEdge` (mặc định 2: +3 % ở E33, hình không đổi; 1 = mặc định của Unreal) |
| `-dxm-anr-scale=N` | Kích thước mạng ANR so với màn hình (mặc định 0.8: +5–7 % fps thật khi bật frame gen, khung tạo thêm hơi mềm; 1 = đầy đủ, nét nhất) |
| `-dxm-fg` | Bật frame gen ANR cho game không có frame gen (như Elden Ring): chuyển động được ước lượng từ chính khung hình. Khung tạo thêm mềm hơn; HUD đứng yên được giữ nguyên từ khung thật, chỉ chữ HUD đang chạy có thể nhòe. Elden Ring: 32 → 56,8 fps (2x) / 79,6 (3x). Không dùng chung với `-dxm-upscale` |
| `-dxm-upscale` | Cho game không có upscale: chọn độ phân giải thấp hơn màn hình trong game, MetalFX (spatial) phóng lên bằng cửa sổ rồi qua DXM-SR của mình cho nét (`-dxm-no-sr` để tắt), không đổi chế độ màn hình. Elden Ring 1168x755: 36,8 fps (1728x1117: ~32). Chuột có thể lệch menu ở game không tự co giãn chuột |
| `-dxm-low-latency` | Chỉ cho tối đa 1 khung chờ trên GPU (giảm trễ khoảng 2 ms; Unreal vốn đã giữ hàng đợi ngắn) |
| `-dxm-warp` | DXM-Warp (kiểu Reflex 2, mặc định tắt): ngay trước khi hiện, khung hình được dịch theo hướng chuột mới nhất, HUD đứng yên. Cần bật DLSS Frame Generation trong game và dùng chuột/trackpad (tay cầm thì không có tác dụng) |
| `-dxm-allow-tearing` | Theo đúng VSync tắt của game (sẽ xé hình khi toàn màn hình). Mặc định luôn đồng bộ màn hình, không xé hình |
| `-dxm-no-mouselook` | Tắt chế độ chuột kiểu Recall (mặc định: game nhận chuyển động chuột trực tiếp khi ẩn con trỏ; lần đầu macOS có thể hỏi quyền Input Monitoring) |
| `-dxm-no-capture` | Tắt chế độ chiếm màn hình khi game toàn màn hình (mặc định bật: macOS đưa thẳng khung hình ra màn hình; khi tắt, WindowServer phải ghép hình và tốn ~22 % GPU, E33 còn 30 thay vì 36.5 fps) |
| `-dxm-hud` / `-dxm-no-hud` | Metal HUD **tối giản** (3–6 dòng: dòng 1 API `D3D12`/`D3D11`/`Vulkan`/`D3D9`/`D3D8` + số `shader tasks`, dòng 2 `CPU usage % + W`, dòng 3 `GPU usage % + W`; bỏ dòng HUD cũ của D3D11 và chữ `Metal 4`; các dòng `DXM-SR` độ phân giải input, `DXM-FG` `2x`/`3x`, `HDR` chỉ xuất hiện khi thực sự bật) |
| `-dxm-hud-opt` / `-dxm-hud-full` | Metal HUD **chế độ tối ưu đầy đủ** (`D3D12MTL_HUD_DETAIL=1`): hiện thêm số shader đang biên dịch, FEX, xung `MHz` CPU/GPU, số passes/render/barriers, draws/dispatches, `Submit CPU ms/f`, `1% Low`, `VRAM/Lib`, preset + độ phân giải `in -> out`, `Base -> Output fps` FG, mức EDR và `Thermal / Power` |
| `-dxm-retina` | Độ phân giải Retina thật |
| `-dxm-dx11` | Chạy game qua đường `d3d11-d3d10` (Direct3D 11 / 10 → Metal 4) thay cho D3D12 |
| `-dxm-d3d11-metal3` | Với game D3D11/D3D10: chuyển về backend Metal 3 dự phòng (`TESSERA_D3D11_METAL4=0`) |
| `-dxm-profile` | Ghi thống kê GPU vào log mỗi 2 giây |
| `-dxm-profile-ms=<ms>` | Ghi thêm mọi lần submit chậm hơn `<ms>` mili giây, kèm tên shader |
| `-dxm-no-shader-cache` | Dịch lại toàn bộ shader (rất chậm, chỉ để thử nghiệm) |
| `-dxm-no-typed-offset` | Tắt bản sửa typed buffer (để so sánh) |
| `-dxm-skip=<tên>` | Bỏ qua các pass có tên shader chứa `<tên>` (nhiều tên cách nhau bằng `\|`; `=TÊN` là khớp đúng tên) |
| `-dxm-no-fsync` | Tắt cả DXMsync và fsync của Wine (chỉ để so sánh; mặc định đang bật DXMsync) |
| `-dxm-dxmsync` / `-dxm-no-dxmsync` | Bật / tắt **DXMsync v3.3** (mặc định **bật**; thêm `-dxm-no-dxmsync` nếu muốn quay về `fsync` của Protium để so sánh A/B). DXMsync là bộ đồng bộ lai direct-futex + hàng đợi `KWAIT_BLOCK` trên macOS của Tessera: 0 wake-up thừa, hết thundering herd, direct-futex cả cho alertable single-object (`WaitForSingleObjectEx`), adaptive mutex spin, `WaitAll` nguyên tử, `PulseEvent` chính xác và phục hồi an toàn sau `SIGKILL` |
| `-dxm-fsync-stats[=<giây>]` | Ghi vào log thống kê các luồng của game ngủ và thức thế nào (mặc định mỗi 10 giây; hỗ trợ cả `fsync` lẫn `DXMsync`) |
| `-dxm-env:TÊN=giá_trị` | Đặt một biến `D3D12MTL_*`, `D3D12METAL_*`, `TESSERA_*`, `MTL_*`, `WINE_FSYNC_*`, `WINE_DXMSYNC_*`, `WINEDXMSYNC`, `WINE_THREAD_INFO_CACHE`, `WINE_THREAD_PRIO_*` hoặc `WINE_YIELD_COALESCE` bất kỳ (ví dụ `-dxm-env:WINE_THREAD_INFO_CACHE=0`, `-dxm-env:WINE_FSYNC_PRECACHE=0`, `-dxm-env:WINE_YIELD_COALESCE=0`, `-dxm-env:WINE_THREAD_PRIO_COALESCE_US=0` để tắt thử từng tối ưu Wine CPU/RPC). Biến tên khác sẽ bị từ chối. |
| `-dxm-crossarch` / `-dxm-fex` (`-dxm-emu=crossarch\|fex\|auto`) | Chọn trình dịch CPU `x86-64` trên ARM64EC: mặc định tự dùng **Apple `CrossArchitecture` (`rosetta_xtajit`)** kết hợp frontend ghi lệnh `d3d12x64.dll` (nhanh hơn FEX ~32% SIMD, gấp ~25× hàm Win32/NTDLL và gấp ~10–14× gọi COM D3D12); thêm `-dxm-fex` để đổi riêng game đó về `FEX` (`libarm64ecfex.dll`; game 32-bit vẫn luôn chạy qua `libwow64fex.dll`). Thêm `-dxm-crossarch-safe` nếu cần chế độ an toàn của CrossArch, hoặc `-dxm-no-x64-frontend` để tắt `d3d12x64.dll` |
| `-dxm-linux` / `-dxm-no-linux` | Chạy game bằng engine Linux (game có Easy Anti-Cheat như Elden Ring) / giữ cách chạy thường. Mặc định: mọi game chạy cách thường; muốn dùng engine Linux thì thêm `-dxm-linux` |
| `-dxm-fps=<N>` / `-dxm-bg-fps=<N>` / `-dxm-chill` | Giới hạn FPS (hoạt động cả khi bật tearing) / giới hạn FPS khi ở nền (mặc định 15) / chế độ tiết kiệm pin 40 fps |
| `-dxm-power=<eco\|balanced\|perf\|auto>` / `-dxm-battery-hdr=<cap\|sdr\|off>` | Hồ sơ điện năng pin/nhiệt (tự bảo vệ quá nhiệt và chống tụt pin khi cắm sạc USB-C nhỏ) / giới hạn sáng XDR khi dùng pin |
| `-dxm-af=<1..16>` / `-dxm-gamma`/`-contrast`/`-vibrance=<N>` / `-dxm-lut=<file.cube>` | Ép lọc vân bề mặt 16× AF / chỉnh màu, hỗ trợ mù màu (`-dxm-colorblind=protan\|deutan\|tritan`) và nạp 3D LUT `.cube` (0 pass phụ) |
| `-dxm-scale-mode=<fit\|fill\|integer\|stretch>` / `-dxm-stream-safe` | Giữ tỉ lệ khung hình hoặc phóng nguyên điểm ảnh (`integer`) / tắt capture màn hình khi quay OBS, Moonlight, Sunshine (tự phát hiện) |
| `-dxm-ime-abc` / `-dxm-no-ime-abc` | Tự chuyển bộ gõ tiếng Việt/CJK sang ABC khi vào game và khôi phục khi Alt-Tab/thoát (mặc định bật) |
| `-dxm-dx9` / `-dxm-mtld3d-metal3` / `-dxm-lossy-rt` | Chạy game Direct3D 9 qua `mtld3d` Metal 4 mặc định (`-dxm-mtld3d-metal3` về Metal 3, `-dxm-no-mtld3d` về WineD3D-Vulkan) / nén lossy render target tiết kiệm VRAM (chỉ áp dụng M2 trở lên) |
| `-dxm-cache-max-gb=<N>` | Tự dọn cache shader/PSO vượt quá `<N>` GB sau khi thoát game (mặc định 4 GB; chạy thủ công `python3 ~/tessera-macos/tools/cache_gc.py`) |
| `-dxm-print` | Không chạy game, chỉ ghi kết quả các flag vào `~/projects/protium-release/logs/steam-tool.log` để kiểm tra |

**msync/fsync/DXMsync:** Wine của Protium có sẵn **fsync** và Tessera bật mặc định **DXMsync v3.3**
(`-dxm-dxmsync` / `-dxm-no-dxmsync`, xây dựng trong `ntdll.so` và `wineserver`, giữ nguyên binary
`wine` đã được Apple ký với quyền chạy x86 qua FEX). Cả hai đều đặt event, semaphore và mutex trong
bộ nhớ chia sẻ để tránh đi qua wineserver; DXMsync kết hợp direct-futex (cả alertable single-object) +
lock-free forwarding + hàng đợi waiter riêng từng luồng nên không đánh thức thừa, giảm 25–35% context
switch/sleep trên game AAA và hỗ trợ `WaitAll` nguyên tử / `PulseEvent` chính xác. Đi kèm là bộ tối ưu
Wine CPU/RPC (cache `set_thread_info` + làm dịu đổi priority Mach, precache `fsync_info`, gom burst
`NtYieldExecution`). Có thể kiểm thử nhanh toàn bộ lớp đồng bộ Wine bằng `tools/test_wine_sync.sh`.

Có thể trộn chung với tham số riêng của game (ví dụ `-windowed`). Flag `-dxm-` gõ sai sẽ được báo
trong log rồi bỏ qua. Muốn quay về như cũ thì xoá trống ô Launch Options.

## Nếu có lỗi

- **"OS Error 260"** khi bấm Play: ô **Launch Options** của game có dạng `TÊN=giá_trị ...
  %command%`. Steam trên Mac không chạy được kiểu đó với công cụ này. Hãy dùng flag `-dxm-…` đặt
  sau `%command%` (mục trên) hoặc đặt tuỳ chọn trong `d3d12-metal.conf`.
- **Nhật ký (log):**
  - `~/projects/protium-release/logs/<appid>.log` (Expedition 33 là 1903340, Lies of P là 1627720).
    Dòng `fps:` cho biết tốc độ, dòng `GPU error` báo lỗi đồ hoạ.
  - `~/projects/protium-release/logs/steam-tool.log`.
- **Tóm tắt lỗi và báo cáo crash** của game Unreal:
  ```bash
  ~/tessera-macos/tools/game_status.sh 1903340
  ```
- **Chạy thử không cần bấm Play** (Steam vẫn phải đang mở và đăng nhập):
  ```bash
  ~/tessera-macos/tools/run_game.sh 1903340
  ```
- **Kiểm tra sức khoẻ môi trường & bộ nhớ đệm (không cần `sudo`):**
  ```bash
  python3 ~/tessera-macos/tools/doctor.py
  python3 ~/tessera-macos/tools/cache_gc.py --dry-run
  ```
- **Cài lại công cụ** (ví dụ sau khi Steam cập nhật):
  ```bash
  ~/tessera-macos/tools/install_steam_tool.sh
  ```

## Thiết lập Unreal tự động

Mỗi lần bấm Play, công cụ ghi vài dòng vào `Engine.ini` của game trong prefix riêng
(`.../AppData/Local/<TênDựÁn>/Saved/Config/Windows/Engine.ini`, mục `[SystemSettings]`):

- mật độ cỏ cây;
- GI và phản chiếu dạng màn hình;
- morph target tính bằng CPU;
- bộ nhớ Nanite và virtual texture nhỏ hơn trên máy 16 GB.

Nếu bạn đã tự đặt cùng biến nào thì giá trị của bạn được giữ nguyên.

## Đã sửa ngày 30/11/2026 (Expedition 33 nhanh gần gấp đôi)

- **Ngân sách bộ nhớ GPU báo thấp hơn mức game đang dùng** khiến Unreal chờ GPU xong ở mỗi lần gửi việc: sửa xong, 25 → 36 fps. Không còn giới hạn RAM mặc định (`D3D12MTL_RAM_PERCENT` để bật lại nếu muốn).
- **~600 lệnh ExecuteIndirect liên tiếp** mỗi lệnh bị kẹp giữa 2 barrier chặn cả GPU: giờ gộp lại, 19 → 25 fps.
- Kết quả query (occlusion/timestamp) do CPU ghi thẳng: +0.8 %.
- **HUD ghi "Composited" = đang chậm:** macOS ghép khung hình của game và ăn ~22 % GPU (30 fps thay vì 36.5). Giờ Steam tool bật chế độ chiếm màn hình khi game toàn màn hình, nên HUD sẽ ghi "Direct".

## So sánh upscaler và frame gen ở E33 (30/11/2026, M1 Pro, nhà kính, đứng yên)

Chế độ 6 của game = 576×373 → 1728×1117 khi chọn FSR.

| Upscaler / frame gen | fps (hiển thị) | Hình |
|---|---|---|
| **MetalFX qua FSR của game (mặc định)** | **38.3** | gần như FSR 3.1, lá cây hơi mềm hơn |
| FSR 3.1 (DLL gốc của AMD) | 37.5 | giữ chi tiết tóc, lá hơn một chút |
| **MetalFX + frame gen FSR của AMD (mặc định khi bật FG)** | **64.1** | sạch khi đứng yên |
| FSR 3.1 + frame gen FSR của AMD | 62.3 | sạch khi đứng yên |
| MetalFX qua DLSS (đã bỏ), 864×559 | 31.5 | nét nhất nhưng lấm tấm |
| TSR | 23.5 | mịn nhất, mềm nhất |

Cách dùng: trong menu đồ hoạ chọn **DLSS** làm upscaler (Tessera-macos thực hiện bằng MetalFX + DXM-SR), bật **DLSS Frame Generation** nếu muốn (ANR). Chọn FSR hoặc XeSS sẽ chạy bằng DLL gốc của game.

## Engine Linux cho game có Easy Anti-Cheat (thử nghiệm, 03/12/2026)
- Game có anti-cheat EAC (ví dụ Elden Ring) chạy bằng Wine bản Linux bên trong macOS (voile-lkd + FEX), vẫn dùng lớp
  D3D12 → Metal của mình. Steam trên Mac vẫn phải mở (game nói chuyện với nó).
- Build một lần: `tools/linux-engine/build-wine.sh`, `tools/linux-engine/build-bridge.sh`,
  `tools/linux-engine/build-steam.sh` (chạy lại `build-steam.sh` sau khi Steam tự cập nhật), rồi
  `tools/install_steam_tool.sh`.
- Trong Steam: Properties → Compatibility → chọn **Tessera-macos**. Lần đầu game biên dịch shader vài phút (màn hình
  đen), các lần sau nhanh hơn.
- Elden Ring: EAC tải thành công, vào tới màn hình tiêu đề và menu đầu. Chưa thử chơi vào game.

## Giới hạn hiện tại

- Ray tracing (DXR 1.1 Inline RayQuery) ở chế độ tuỳ chọn (`-dxm-rt`, cần chip hỗ trợ RT phần cứng như M3/Apple9+ để đạt hiệu năng tốt).
- Nanite trên M1/M2 (Apple7/8) chạy qua giả lập atomic 64-bit (`A64_FBF`, `A64_HSR`, `A64_V2`, `VSM_EARLYZ` đã bật mặc định); từ M3 (Apple9+) trở lên dùng atomic 64-bit phần cứng.
- Trên Mac `<= 16 GB` UMA, các bản sao shader tạm khi biên dịch PSO được tách sang malloc zone riêng `d3d12mtl.pso_jobs` (kèm deduplication DXIL + xả nền tự động) và giới hạn pool allocator mặc định ở `128 MB` (`256 MB` trên máy `> 16 GB`) để giảm phân mảnh RAM mà không làm chậm tốc độ tải shader.

**Cập nhật các phần lấy từ dự án khác:** chạy `tools/update_upstream.sh --check` để xem có bản mới không
(launcher của Protium, DirectX-Headers, DXC). Chạy `tools/update_upstream.sh` (không có
`--check`) thì nó tự cập nhật, build lại, chạy test; chỉ khi test qua hết mới commit và push lên GitHub, còn hỏng thì trả lại như cũ.
