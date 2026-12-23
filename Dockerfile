# The same base as the browser app, with what UxPlay needs: docker build --platform linux/arm64 -t fos-cast-build .
FROM debian:sid-slim
RUN printf 'APT::Install-Recommends "0";\nAcquire::Languages "none";\n' > /etc/apt/apt.conf.d/90fos \
 && apt-get update && apt-get install -y make cmake gcc g++ pkg-config python3 squashfs-tools libssl-dev libplist-dev libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
    gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-plugins-bad gstreamer1.0-libav gstreamer1.0-tools ca-certificates glib-networking && apt-get clean
# FFmpeg with nothing but the three decoders that are needed. That of Debian brings 120 MB of other formats.
RUN sed 's/^Types: deb$/Types: deb-src/' /etc/apt/sources.list.d/debian.sources > /etc/apt/sources.list.d/source.sources && apt-get update \
 && apt-get install -y dpkg-dev nasm && mkdir /ffmpeg && cd /ffmpeg && apt-get source --only-source ffmpeg && rm -f *.dsc *.asc && cd ffmpeg-*/ \
 && ./configure --prefix=/opt/ffmpeg --enable-shared --disable-static --disable-everything --disable-autodetect --disable-programs --disable-doc --disable-network \
    --enable-decoder=aac,alac,h264 --enable-parser=h264,aac --enable-gpl && make -s -j6 && make -s install && cp COPYING.GPLv2 LICENSE.md debian/copyright /opt/ffmpeg/ && ls -l /opt/ffmpeg/lib
