#pragma once

#include <QTranslator>

// Releases use windeployqt --no-translations. Translate the stock Qt
// controls used by this Korean UI without depending on system .qm files.
class KoreanWidgetTranslator final : public QTranslator
{
public:
    bool isEmpty() const override { return false; }

    QString translate(const char* context, const char* source,
                      const char*, int) const override
    {
        const QLatin1StringView scope(context);
        if (scope != "QPlatformTheme" && scope != "QDialogButtonBox"
            && scope != "QMessageBox" && scope != "QKeySequenceEdit"
            && scope != "QColorDialog" && scope != "QLineEdit"
            && scope != "QWidgetTextControl")
            return {};

        static constexpr struct { const char* source; const char* label; } labels[] = {
            {"OK", "확인"}, {"Cancel", "취소"}, {"&Yes", "예(&Y)"}, {"&No", "아니요(&N)"},
            {"Yes", "예"}, {"No", "아니요"}, {"Retry", "다시 시도"}, {"Discard", "변경 사항 버리기"},
            {"Save", "저장"}, {"Open", "열기"}, {"Close", "닫기"}, {"Apply", "적용"},
            {"Reset", "초기화"}, {"Restore Defaults", "기본값 복원"},
            {"Show Details...", "자세히 보기…"}, {"Hide Details...", "세부 정보 숨기기"},
            {"Press shortcut", "단축키 입력"}, {"%1, ...", "%1, …"},
            {"&Undo", "실행 취소(&U)"}, {"&Redo", "다시 실행(&R)"},
            {"Cu&t", "잘라내기(&T)"}, {"&Copy", "복사(&C)"}, {"&Paste", "붙여넣기(&P)"},
            {"Delete", "삭제"}, {"Select All", "모두 선택"},
            {"&Basic colors", "기본 색(&B)"}, {"&Custom colors", "사용자 지정 색(&C)"},
            {"&Add to Custom Colors", "사용자 지정 색에 추가(&A)"},
            {"&Pick Screen Color", "화면에서 색 선택(&P)"},
            {"Cursor at %1, %2 Press ESC to cancel", "커서 위치 %1, %2  ·  Esc로 취소"},
            {"Hu&e:", "색상(&E)"}, {"&Sat:", "채도(&S)"}, {"&Val:", "명도(&V)"},
            {"&Red:", "빨강(&R)"}, {"&Green:", "초록(&G)"}, {"Bl&ue:", "파랑(&U)"},
            {"&HTML:", "색상 코드(&H)"}
        };
        for (const auto& entry : labels)
            if (qstrcmp(source, entry.source) == 0)
                return QString::fromUtf8(entry.label);
        return {};
    }
};
