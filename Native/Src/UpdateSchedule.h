#pragma once
#include <windows.h>
#include <cstdint>

// 更新检查以本地上午 10 点为换日点，一个周期从当天 10 点持续到次日 10 点。
namespace UpdateSchedule
{
	constexpr int checkHour = 10;

	inline long long civilDay(int year, int month, int day)
	{
		year -= month <= 2 ? 1 : 0;
		const int era = (year >= 0 ? year : year - 399) / 400;
		const unsigned yearOfEra = static_cast<unsigned>(year - era * 400);
		const unsigned shiftedMonth = static_cast<unsigned>(month + (month > 2 ? -3 : 9));
		const unsigned dayOfYear = (153u * shiftedMonth + 2u) / 5u + static_cast<unsigned>(day) - 1u;
		const unsigned dayOfEra = yearOfEra * 365u + yearOfEra / 4u - yearOfEra / 100u + dayOfYear;
		return static_cast<long long>(era) * 146097LL + static_cast<long long>(dayOfEra) - 719468LL;
	}

	// 00:00–09:59 仍属于前一个检查周期；10:00 起进入当天的新周期。
	inline long long cycleDay(const SYSTEMTIME& local)
	{
		return civilDay(local.wYear, local.wMonth, local.wDay) - (local.wHour < checkHour ? 1 : 0);
	}

	inline bool due(long long lastDay, long long cycleDay, int intervalDays)
	{
		return lastDay == 0 || cycleDay - lastDay >= intervalDays;
	}

	// 严格早于 10 点：等当天 10 点；10:00 整及之后：下一次检查窗口从次日 10 点开始。
	inline unsigned long long msUntilNextCheck(const SYSTEMTIME& local)
	{
		const unsigned long long now = ((static_cast<unsigned long long>(local.wHour) * 60ull + local.wMinute) * 60ull
			+ local.wSecond) * 1000ull + local.wMilliseconds;
		constexpr unsigned long long checkTime = static_cast<unsigned long long>(checkHour) * 60ull * 60ull * 1000ull;
		constexpr unsigned long long day = 24ull * 60ull * 60ull * 1000ull;
		return now < checkTime ? checkTime - now : day - now + checkTime;
	}
}
