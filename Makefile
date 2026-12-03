CXX ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra
PKGS := libavformat libavcodec libswscale libswresample libavutil sdl2

ICON := icon.png

# アイコンは .incbin で埋め込むので、差し替えたら再ビルドが要る
mini_player: main.cpp $(ICON)
	$(CXX) $(CXXFLAGS) -DICON_PATH='"$(abspath $(ICON))"' $(shell pkg-config --cflags $(PKGS)) -o $@ $< $(shell pkg-config --libs $(PKGS)) -pthread

clean:
	rm -f mini_player

.PHONY: clean
