#pragma once
#include "ShapeArea.h"

class ShapePatina : public ShapeArea
{
public:
	static constexpr uint64_t kTag = 1ull << 10;
	virtual uint64_t typeMask() const override { return kTag | ShapeArea::kTag; }
	ShapePatina(AnnotHost* win);
	std::unique_ptr<ShapeBase> clone(AnnotHost* host) const override
	{
		auto p = std::make_unique<ShapePatina>(*this);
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
	// 帧外重烘：下层标注变了就按新位置重新取样。
	// 离屏烘焙会切 D2D target 并回读像素（CopyFromBitmap/Map），必须在绘制批次之外做；
	// 放在 paint 里会打断正在 BeginDraw 的那一帧，表现为拖动标注时选区信息栏忽隐忽现。
	void rebuildEffect() { dirty = true; rebuild(); }
private:
	void rebuild();
	Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushBusy;
	int strength{ 15 };
	bool useGreen{ true };
	bool showWm{ true };
	int wmPlan{ 0 };
	int wmSize{ 20 };
	// 每次新建包浆换一个种子：固定种子会让每次的第一行戳记都是同一个名字
	uint64_t seedSalt_{ 0 };
	bool dirty{ true };
};
