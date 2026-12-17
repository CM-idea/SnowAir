#pragma once
#include <include/Ling.h>
#include "ShapeArea.h"

class ShapeMosaic : public ShapeArea
{
public:
	static constexpr uint64_t kTag = 1ull << 9;
	virtual uint64_t typeMask() const override { return kTag | ShapeArea::kTag; }
	ShapeMosaic(AnnotHost* win, bool invert = false);
	std::unique_ptr<ShapeBase> clone(AnnotHost* host) const override
	{
		auto p = std::make_unique<ShapeMosaic>(*this);
		p->win = host;
		p->isUndo = false;
		return p;
	}
	void paint(ID2D1DeviceContext* ctx) override;
	void paintHint(ID2D1DeviceContext* ctx) override;
	void applyStyle();
	void syncToolFromShape() const override;
	float stylePrimarySize() const override { return strokeWidth; }
	// 重新采样并生成效果位图：下层标注移动或改样式后必须调用，否则滤镜中仍是旧内容
	void rebuildEffect() { buildEffectBitmap(); }
	bool isInvert() const { return invert; }
protected:
	void onGeometryChanged() override;
	void onGeometrySettled() override;
private:
	void resetMosaic();
	void buildEffectBitmap();
	Microsoft::WRL::ComPtr<ID2D1Bitmap> createEffectBitmap();
	D2D1_RECT_F sampleAabb() const; // 旋转后轴对齐包围盒
	void mosaicPixels(BYTE* bits, UINT32 pitch, UINT32 width, UINT32 height, int blockSize);
	void blurPixels(BYTE* bits, UINT32 pitch, UINT32 width, UINT32 height, int radius);
	void invertPixels(BYTE* bits, UINT32 pitch, UINT32 width, UINT32 height);
private:
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
	Microsoft::WRL::ComPtr<ID2D1Bitmap> mosaicBitmap;
	Microsoft::WRL::ComPtr<ID2D1BitmapBrush> mosaicBrush;
	// 演示画布（实时桌面）没有会话底图时，在图形创建那一刻拍下的桌面快照，当取样源用
	Microsoft::WRL::ComPtr<ID2D1Bitmap1> liveSource;
	D2D1_POINT_2F mosaicOrigin{ 0.f, 0.f };
	D2D1_RECT_F mosaicSample{ 0, 0, 0, 0 }; // 含 pad 的取样区（轴对齐）
	float strokeWidth{ 1.f };
	bool isBlur{ false };
	bool invert{ false };
	uint32_t effectSeed_{ 0 };   // 马赛克/模糊的噪声种子（同一形状重建时保持稳定）
};
