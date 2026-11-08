# RULES_ASSUMPTIONS.md — Giả định về các quy tắc chưa rõ

Mỗi cờ của `RuleVariant` (src/core/rules.hpp), giá trị mặc định, căn cứ trong đề, trạng thái xác nhận.

| Cờ | Mặc định | Căn cứ trong đề | Trạng thái |
|---|---|---|---|
| `layout` | `EVEN_R` | Hình 1: hàng chẵn lệch phải. Không có văn bản xác nhận rõ. | ❌ Chưa xác nhận |
| `waitCostsFuel` | `false` | Đề chỉ nói "tiêu thụ nhiên liệu khi di chuyển". Không nhắc chi phí đợi. | ❌ Chưa xác nhận |
| `refill` | `BOTH_IDLE` | Đề: "Nếu một xe tiếp nhiên liệu ở cùng ô với một xe tuần tra trong một hoặc nhiều bước, nhiên liệu của xe tuần tra sẽ tự động được nạp đầy". Không rõ "ở cùng ô" nghĩa là gì khi đang di chuyển dở dang. | ❌ Chưa xác nhận |
| `collectAtDayStart` | `false` | Đề: "Khi một xe tuần tra đến một điểm, nó sẽ tự động thu thập được một phần udon". Không rõ "đến" gồm cả đã đứng sẵn từ ngày hôm trước. | ❌ Chưa xác nhận |
| `trafficCountsMove` | `false` | Đề: "Lưu lượng giao thông được tính bằng cách cộng tổng số bước dừng lại của tất cả các tác nhân trong mỗi ô đường bộ". Chỉ nói "dừng lại", không nói về step đang di chuyển. | ❌ Chưa xác nhận |
| `forcedWaitIsStop` | `true` | Đề không nói gì về thời gian dừng "bị buộc" (hết bước/nguyên liệu). Giả định an toàn: tính là dừng. | ❌ Chưa xác nhận |

## Câu hỏi cho ban tổ chức

1. **Phản hồi không hợp lệ bị xử lý thế nào?** Đề: "Khi một câu trả lời được máy chủ chấp nhận, bạn sẽ được thông báo câu trả lời đó là hợp lệ hay không hợp lệ". Không rõ một phản hồi không hợp lệ (ví dụ: MOVE không đủ step, MOVE vào Ao) có làm mất lượt không, hay dùng câu trả lời hợp lệ cuối cùng trước đó.
2. **Traffic tính "số bước dừng" gồm những gì?** Có tính cả step đang di chuyển trên ô đường không (tác nhân "đang ở trên" ô đó trong c step)? Có tính forced wait không? Có tính cả refuel không (đề nói "tất cả các tác nhân", giả định là có)?
3. **Điều kiện nạp nhiên liệu chính xác?** "Ở cùng ô trong >= 1 step" — có nghĩa là cùng đang WAIT/WAIT trên ô đó, hay chỉ cần cùng "có mặt" trên ô đó ở một step bất kể có đang di chuyển không? Có cần cả hai cùng bắt đầu từ đầu step đó, hay chỉ cần giao nhau?
4. **Xe tuần tra đứng sẵn trên spot từ cuối ngày trước, có được thu udon đầu ngày sau không?**
5. **Layout lục giác**: hàng chẵn hay hàng lẻ lệch phải? (Hình 1 gợi ý even-r nhưng cần xác nhận.)
6. **F_max** (nhiên liệu tối đa) là bao nhiêu?
7. **Ngưỡng đông đúc và ngưỡng ùn tắc** cụ thể?
8. **Số đội** trong mỗi trận đấu (ảnh hưởng độ phân tán khi tính traffic)?
9. **Thời gian phản hồi mỗi ngày** là bao nhiêu (giây)?
10. **Số step mỗi ngày** và có bước nào không (ví dụ step của MOVE bắt đầu ở t nhưng cần kết thúc <= S, hay chỉ cần kết thúc < S)?
