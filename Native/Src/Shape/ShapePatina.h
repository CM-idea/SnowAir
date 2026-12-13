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
	// 只标脏、不立刻重建：拖动标注时包浆暂时不画（避免旧位图盖住跟手位置），
	// 松手后的第一帧 paint 再按新位置重烘。
	void invalidate() { dirty = true; }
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
