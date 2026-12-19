// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

template<typename T, int N>
class Queue {
    T buffer[N];
    volatile int head = 0;
    volatile int tail = 0;
    volatile int count = 0;

public:
    bool push(const T& item) {
        if (count >= N) return false;
        buffer[head] = item;
        head = (head + 1) % N;
        count++;
        return true;
    }

    bool pop(T& item) {
        if (count == 0) return false;
        item = buffer[tail];
        tail = (tail + 1) % N;
        count--;
        return true;
    }

    bool isEmpty() const { return count == 0; }
    bool isFull() const { return count >= N; }
    int size() const { return count; }
};
