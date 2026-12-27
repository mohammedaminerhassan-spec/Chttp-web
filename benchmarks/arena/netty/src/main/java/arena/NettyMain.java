package arena;

import io.netty.bootstrap.ServerBootstrap;
import io.netty.buffer.ByteBuf;
import io.netty.buffer.Unpooled;
import io.netty.channel.*;
import io.netty.channel.epoll.Epoll;
import io.netty.channel.epoll.EpollEventLoopGroup;
import io.netty.channel.epoll.EpollServerSocketChannel;
import io.netty.channel.nio.NioEventLoopGroup;
import io.netty.channel.socket.SocketChannel;
import io.netty.channel.socket.nio.NioServerSocketChannel;
import io.netty.handler.codec.http.*;
import io.netty.util.AsciiString;

import java.nio.charset.StandardCharsets;

public class NettyMain {
    private static final ByteBuf PLAIN_BUF = Unpooled.unreleasableBuffer(
            Unpooled.directBuffer().writeBytes("Hello, World!".getBytes(StandardCharsets.UTF_8)));
    private static final ByteBuf JSON_BUF = Unpooled.unreleasableBuffer(
            Unpooled.directBuffer().writeBytes("{\"message\":\"Hello, World!\"}".getBytes(StandardCharsets.UTF_8)));
    private static final AsciiString CT_PLAIN = AsciiString.cached("text/plain; charset=utf-8");
    private static final AsciiString CT_JSON = AsciiString.cached("application/json");
    private static final AsciiString CL_PLAIN = AsciiString.cached("13");
    private static final AsciiString CL_JSON = AsciiString.cached("27");

    public static void main(String[] args) throws Exception {
        int port = Integer.parseInt(System.getenv().getOrDefault("PORT", "8080"));
        int threads = Runtime.getRuntime().availableProcessors();
        String tenv = System.getenv("THREADS");
        if (tenv != null && !tenv.isBlank()) {
            try {
                int tv = Integer.parseInt(tenv);
                if (tv > 0) threads = tv;
            } catch (NumberFormatException ignored) {}
        }

        boolean useEpoll = Epoll.isAvailable();
        EventLoopGroup boss = useEpoll ? new EpollEventLoopGroup(1) : new NioEventLoopGroup(1);
        EventLoopGroup workers = useEpoll ? new EpollEventLoopGroup(threads) : new NioEventLoopGroup(threads);
        try {
            ServerBootstrap b = new ServerBootstrap();
            b.group(boss, workers)
                    .channel(useEpoll ? EpollServerSocketChannel.class : NioServerSocketChannel.class)
                    .option(ChannelOption.SO_BACKLOG, 4096)
                    .childOption(ChannelOption.TCP_NODELAY, true)
                    .childHandler(new ChannelInitializer<SocketChannel>() {
                        @Override
                        protected void initChannel(SocketChannel ch) {
                            ch.pipeline()
                                    .addLast(new HttpServerCodec(4096, 8192, 8192, false))
                                    .addLast(new SimpleChannelInboundHandler<HttpRequest>() {
                                        @Override
                                        protected void channelRead0(ChannelHandlerContext ctx, HttpRequest req) {
                                            String uri = req.uri();
                                            FullHttpResponse resp;
                                            if ("/plaintext".equals(uri)) {
                                                resp = new DefaultFullHttpResponse(HttpVersion.HTTP_1_1, HttpResponseStatus.OK, PLAIN_BUF.duplicate(), false);
                                                resp.headers().set(HttpHeaderNames.CONTENT_TYPE, CT_PLAIN);
                                                resp.headers().set(HttpHeaderNames.CONTENT_LENGTH, CL_PLAIN);
                                            } else if ("/json".equals(uri)) {
                                                resp = new DefaultFullHttpResponse(HttpVersion.HTTP_1_1, HttpResponseStatus.OK, JSON_BUF.duplicate(), false);
                                                resp.headers().set(HttpHeaderNames.CONTENT_TYPE, CT_JSON);
                                                resp.headers().set(HttpHeaderNames.CONTENT_LENGTH, CL_JSON);
                                            } else {
                                                resp = new DefaultFullHttpResponse(HttpVersion.HTTP_1_1, HttpResponseStatus.NOT_FOUND, Unpooled.EMPTY_BUFFER, false);
                                                resp.headers().set(HttpHeaderNames.CONTENT_LENGTH, "0");
                                            }
                                            ctx.writeAndFlush(resp, ctx.voidPromise());
                                        }
                                    });
                        }
                    });
            b.bind("127.0.0.1", port).sync().channel().closeFuture().sync();
        } finally {
            workers.shutdownGracefully();
            boss.shutdownGracefully();
        }
    }
}
