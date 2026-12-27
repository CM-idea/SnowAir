#pragma once
#include "ShapeArea.h"

class ShapeWatermark : public ShapeArea
{
public:
	static constexpr uint64_t kTag = 1ull << 11;
	virtual uint64_t typeMask() const override { return kTag | ShapeArea::kTag; }
	ShapeWatermark(AnnotHost* win);
	std::unique_ptr<ShapeBase> clone(AnnotHost* host) const override
	{
		auto p = std::make_unique<ShapeWatermark>(*this);
		p->win = host;
		p->isUndo = false;
		return p;
	}
	void paint(ID2D1DeviceContext* ctx) override;
	bool isViewportFilter() override { return true; };
	bool hitErase(const float x, const float y) override { (void)x; (void)y; return false; };
	void mouseMove(const float x, const float y) override { (void)x; (void)y; hoverDraggerIndex = -1; };
	void setViewport(const D2D1_RECT_F& vp);
	void applyStyle();
	// 反向把水印文字/字号/角度/透明度载入属性栏，供贴图、图片编辑器重新打开时编辑。
	void syncToolFromShape() const override;
	// 图片编辑器按图片放置倍率重排标注时，字号也必须跟图像内容一起缩放。
	bool scaleBy(float pivotX, float pivotY, float angleRad, float sx, float sy) override;
	// 已输入文字的水印：切到其它工具时保留，不被视口滤镜清理掉
	bool sticky() const { return sticky_; }
private:
	void rebuildFormat();
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
	Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
	float fontSize{ 25.f };
	float angleDeg{ 45.f };
	std::wstring text;
	std::wstring fontFamily;
	bool sticky_{ false };
};
