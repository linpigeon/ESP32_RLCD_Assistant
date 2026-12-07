using System.Buffers.Binary;
using System.Net;
using System.Net.Http;
using System.Net.Sockets;
using System.Text;
using Concentus;
using Concentus.Enums;
using Esp32AssistantManager.Models;
using Esp32AssistantManager.Services;
using Esp32AssistantManager.ViewModels;

namespace Esp32AssistantManager.Tests;

public sealed class VoiceLifecycleTests
{
    [Fact]
    public async Task VoiceAssistant_StopAndDisposeWithoutStartAreSafe()
    {
        var service = new VoiceAssistantService();

        await service.StopAsync();
        await service.DisposeAsync();
        await service.DisposeAsync();
    }

    [Fact]
    public async Task AudioService_StopBeforeStartAndDisposeAreSafe()
    {
        var service = new Esp32AudioService();

        await service.StopAsync();
        await service.StopAsync();
        service.Dispose();
        service.Dispose();
    }

    [Fact]
    public void AudioService_SignedControlPacketMatchesHmacFormat()
    {
        var token = new string('a', 64);
        var key = Encoding.ASCII.GetBytes(token);
        var packet = Esp32AudioService.CreateSignedControlPacket(1, 42u, key);

        Assert.Equal(44, packet.Length);
        Assert.Equal((byte)'E', packet[0]);
        Assert.Equal((byte)'A', packet[1]);
        Assert.Equal((byte)'V', packet[2]);
        Assert.Equal((byte)'1', packet[3]);
        Assert.Equal(1, packet[4]);
        Assert.Equal(32, System.Buffers.Binary.BinaryPrimitives.ReadUInt16LittleEndian(packet.AsSpan(6, 2)));
        Assert.Equal(42u, System.Buffers.Binary.BinaryPrimitives.ReadUInt32LittleEndian(packet.AsSpan(8, 4)));

        using var hmac = new System.Security.Cryptography.HMACSHA256(key);
        var expected = hmac.ComputeHash(packet, 0, 12);
        Assert.Equal(expected, packet[12..]);
        Assert.True(Esp32AudioService.VerifySignedControlPacket(packet, key));
    }

    [Fact]
    public void AudioService_VerifySignedControlPacketChecksHmacForTypes6To9()
    {
        var key = Encoding.ASCII.GetBytes(new string('b', 64));
        var wrongKey = Encoding.ASCII.GetBytes(new string('c', 64));
        byte[] types = [Esp32AudioService.WakeEvent, Esp32AudioService.SpeechStart, Esp32AudioService.SpeechEnd, Esp32AudioService.BargeIn];

        foreach (var type in types)
        {
            var packet = Esp32AudioService.CreateSignedControlPacket(type, 100u + type, key);
            Assert.True(Esp32AudioService.VerifySignedControlPacket(packet, key));
            Assert.False(Esp32AudioService.VerifySignedControlPacket(packet, wrongKey));

            var tampered = (byte[])packet.Clone();
            tampered[4] ^= 0x01;
            Assert.False(Esp32AudioService.VerifySignedControlPacket(tampered, key));

            var truncated = packet[..43];
            Assert.False(Esp32AudioService.VerifySignedControlPacket(truncated, key));
        }
    }

    [Fact]
    public async Task AudioService_LoopbackHandlesLocalWakeAckSpeechEndFlushAndBargeIn()
    {
        var token = new string('d', 64);
        var key = Encoding.ASCII.GetBytes(token);
        using var mockBoard = new UdpClient(new IPEndPoint(IPAddress.Loopback, 0));
        var boardPort = ((IPEndPoint)mockBoard.Client.LocalEndPoint!).Port;

        using var audio = new Esp32AudioService();
        var wakeEvents = 0;
        var speechEnds = 0;
        var bargeIns = 0;
        var utteranceTcs = new TaskCompletionSource<BoardUtteranceEventArgs>(TaskCreationOptions.RunContinuationsAsynchronously);
        var wakeTcs = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
        var bargeInTcs = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
        audio.BoardWakeDetected += (_, _) =>
        {
            Interlocked.Increment(ref wakeEvents);
            wakeTcs.TrySetResult(true);
        };
        audio.BoardSpeechEnded += (_, _) => Interlocked.Increment(ref speechEnds);
        audio.BargeInDetected += (_, _) =>
        {
            Interlocked.Increment(ref bargeIns);
            bargeInTcs.TrySetResult(true);
        };
        audio.UtteranceDetected += (_, e) => utteranceTcs.TrySetResult(e);

        IPEndPoint? clientEp = null;
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(10));
        var boardTask = Task.Run(async () =>
        {
            // 1. 收到 START 控制包并回 12B ACK
            while (true)
            {
                var res = await mockBoard.ReceiveAsync(cts.Token);
                clientEp = res.RemoteEndPoint;
                if (res.Buffer.Length == 44 && res.Buffer[4] == 1 && Esp32AudioService.VerifySignedControlPacket(res.Buffer, key))
                {
                    var ack = new byte[12];
                    Buffer.BlockCopy(res.Buffer, 0, ack, 0, 12);
                    BinaryPrimitives.WriteUInt16LittleEndian(ack.AsSpan(6, 2), 0);
                    await mockBoard.SendAsync(ack, clientEp, cts.Token);
                    break;
                }
            }
            // 2. 监听 WAKE_EVENT 并回签 ACK
            while (true)
            {
                var res = await mockBoard.ReceiveAsync(cts.Token);
                if (res.Buffer.Length == 44 && res.Buffer[4] == Esp32AudioService.WakeEvent &&
                    Esp32AudioService.VerifySignedControlPacket(res.Buffer, key))
                {
                    var seq = BinaryPrimitives.ReadUInt32LittleEndian(res.Buffer.AsSpan(8, 4));
                    var ack = Esp32AudioService.CreateSignedControlPacket(Esp32AudioService.WakeEvent, seq, key);
                    await mockBoard.SendAsync(ack, res.RemoteEndPoint, cts.Token);
                    break;
                }
            }
        }, cts.Token);

        await audio.StartAsync("udp://127.0.0.1:5005", token, cts.Token, audioPort: boardPort);

        // 验证本地 0 延迟唤醒音效触发（收到匹配 seq 的签名 ACK，且不误触发 BoardWakeDetected）
        var localWakeHandled = await audio.TryPlayLocalWakeAsync(cts.Token, ackTimeoutMs: 1000, localHoldMs: 20);
        await boardTask;
        Assert.True(localWakeHandled);
        Assert.Equal(0, wakeEvents);
        Assert.NotNull(clientEp);

        // 验证板端主动发 WakeEvent (非 ACK seq) 触发 BoardWakeDetected
        var unsolicitedWake = Esp32AudioService.CreateSignedControlPacket(Esp32AudioService.WakeEvent, 9999u, key);
        await mockBoard.SendAsync(unsolicitedWake, clientEp!, cts.Token);
        Assert.True(await wakeTcs.Task.WaitAsync(TimeSpan.FromSeconds(2), cts.Token));
        Assert.Equal(1, wakeEvents);

        // 验证发送 8 帧（480 ms）语音 Opus 后收到 SpeechEnd (8) 立即 flush，无需等待 750 ms 静音超时
        var encoder = OpusCodecFactory.CreateEncoder(16000, 1, OpusApplication.OPUS_APPLICATION_VOIP);
        var tone = new short[960];
        for (var i = 0; i < tone.Length; i++)
        {
            tone[i] = (short)(8000.0 * Math.Sin(2.0 * Math.PI * 440.0 * i / 16000.0));
        }
        var encoded = new byte[512];
        var sw = System.Diagnostics.Stopwatch.StartNew();
        for (uint seq = 1; seq <= 8; seq++)
        {
            var len = encoder.Encode(tone.AsSpan(), 960, encoded.AsSpan(), encoded.Length);
            var pkt = new byte[12 + len];
            pkt[0] = (byte)'E'; pkt[1] = (byte)'A'; pkt[2] = (byte)'V'; pkt[3] = (byte)'1';
            pkt[4] = 0; pkt[5] = 1;
            BinaryPrimitives.WriteUInt16LittleEndian(pkt.AsSpan(6, 2), (ushort)len);
            BinaryPrimitives.WriteUInt32LittleEndian(pkt.AsSpan(8, 4), seq);
            Buffer.BlockCopy(encoded, 0, pkt, 12, len);
            await mockBoard.SendAsync(pkt, clientEp!, cts.Token);
        }
        var speechEndPkt = Esp32AudioService.CreateSignedControlPacket(Esp32AudioService.SpeechEnd, 10001u, key);
        await mockBoard.SendAsync(speechEndPkt, clientEp!, cts.Token);
        var utterance = await utteranceTcs.Task.WaitAsync(TimeSpan.FromSeconds(2), cts.Token);
        Assert.True(sw.ElapsedMilliseconds < 600, $"Expected fast SpeechEnd flush (<600ms), took {sw.ElapsedMilliseconds}ms");
        Assert.True(utterance.Wav.Length > 44);
        Assert.True(speechEnds >= 1);

        // 验证板端发送 BargeIn (9) 触发事件
        var bargeInPkt = Esp32AudioService.CreateSignedControlPacket(Esp32AudioService.BargeIn, 10002u, key);
        await mockBoard.SendAsync(bargeInPkt, clientEp!, cts.Token);
        Assert.True(await bargeInTcs.Task.WaitAsync(TimeSpan.FromSeconds(2), cts.Token));
        Assert.Equal(1, bargeIns);

        await audio.StopAsync();
    }

    [Fact]
    public void AudioService_ComputeRmsWithoutDcIgnoresConstantOffset()
    {
        var samples = new short[960];
        Array.Fill(samples, (short)12000);

        var rms = Esp32AudioService.ComputeRmsWithoutDc(samples);

        Assert.InRange(rms, 0, 0.0001);
    }

    [Fact]
    public void AudioService_PreprocessSamplesBoostsQuietSpeechAndRemovesDc()
    {
        const int sampleRate = 16000;
        var raw = new short[sampleRate];
        for (var i = 0; i < raw.Length; i++)
        {
            var speech = 600.0 * Math.Sin(2.0 * Math.PI * 400.0 * i / sampleRate);
            raw[i] = (short)Math.Round(speech + 4000.0);
        }

        var (processed, stats) = Esp32AudioService.PreprocessSamples(raw);

        Assert.Equal(1.0, stats.DurationSeconds);
        Assert.True(stats.AppliedGain > 3.0, $"Expected gain > 3.0, got {stats.AppliedGain}");
        var processedRms = Esp32AudioService.ComputeRmsWithoutDc(processed);
        Assert.True(processedRms > stats.RawRms * 2.5, $"Expected processed RMS {processedRms} > raw RMS {stats.RawRms}");
        var mean = processed.Average(v => (double)v);
        Assert.InRange(Math.Abs(mean), 0, 100);
    }

    [Fact]
    public async Task VoiceAssistant_TwoStageWakeAndOneShotPreserveCommandText()
    {
        await using var service = new VoiceAssistantService();
        var t0 = new DateTimeOffset(2026, 12, 2, 15, 0, 0, TimeSpan.Zero);

        var oneShot = service.ResolveWakeCommand("牢大，今天 CPU 占用多少？", t0);
        Assert.Equal(WakeResolutionKind.Command, oneShot.Kind);
        Assert.True(oneShot.TriggeredByWakeWord);
        Assert.Equal("今天 CPU 占用多少？", oneShot.Command);

        var noWake = service.ResolveWakeCommand("今天天气怎么样", t0.AddSeconds(1));
        Assert.Equal(WakeResolutionKind.NoWake, noWake.Kind);

        var wakeOnly = service.ResolveWakeCommand("老大。", t0.AddSeconds(2));
        Assert.Equal(WakeResolutionKind.WakeOnly, wakeOnly.Kind);
        Assert.True(wakeOnly.TriggeredByWakeWord);

        var followUp = service.ResolveWakeCommand("今天天气怎么样", t0.AddSeconds(5));
        Assert.Equal(WakeResolutionKind.Command, followUp.Kind);
        Assert.False(followUp.TriggeredByWakeWord);
        Assert.Equal("今天天气怎么样", followUp.Command);

        var afterConsumed = service.ResolveWakeCommand("再问一句", t0.AddSeconds(6));
        Assert.Equal(WakeResolutionKind.NoWake, afterConsumed.Kind);

        var wakeAgain = service.ResolveWakeCommand("牢大", t0.AddSeconds(10));
        Assert.Equal(WakeResolutionKind.WakeOnly, wakeAgain.Kind);

        var expired = service.ResolveWakeCommand("超时后的指令", t0.AddSeconds(26));
        Assert.Equal(WakeResolutionKind.NoWake, expired.Kind);

        var idleExit = service.ResolveWakeCommand("再见", t0.AddSeconds(30));
        Assert.Equal(WakeResolutionKind.NoWake, idleExit.Kind);

        var wakeAndExit = service.ResolveWakeCommand("牢大，退下吧。", t0.AddSeconds(31));
        Assert.Equal(WakeResolutionKind.ExitConversation, wakeAndExit.Kind);

        var wakeForExit = service.ResolveWakeCommand("你好牢大", t0.AddSeconds(35));
        Assert.Equal(WakeResolutionKind.WakeOnly, wakeForExit.Kind);

        var awakeExit = service.ResolveWakeCommand("拜拜！", t0.AddSeconds(40));
        Assert.Equal(WakeResolutionKind.ExitConversation, awakeExit.Kind);

        var afterExit = service.ResolveWakeCommand("还能继续吗", t0.AddSeconds(41));
        Assert.Equal(WakeResolutionKind.NoWake, afterExit.Kind);

        var wakeForSong = service.ResolveWakeCommand("牢大", t0.AddSeconds(45));
        Assert.Equal(WakeResolutionKind.WakeOnly, wakeForSong.Kind);

        var nonExitSentence = service.ResolveWakeCommand("再见的歌词是什么", t0.AddSeconds(48));
        Assert.Equal(WakeResolutionKind.Command, nonExitSentence.Kind);
        Assert.Equal("再见的歌词是什么", nonExitSentence.Command);
    }

    [Fact]
    public async Task DeepSeekAsrService_PostsMultipartWavAndParsesText()
    {
        HttpRequestMessage? captured = null;
        string? capturedBody = null;
        using var handler = new StubHttpMessageHandler(async request =>
        {
            captured = request;
            capturedBody = await request.Content!.ReadAsStringAsync();
            return new HttpResponseMessage(HttpStatusCode.OK)
            {
                Content = new StringContent("""{"request_id":"req_1","text":" 你好小智，查一下天气 ","duration_ms":1400}""", Encoding.UTF8, "application/json")
            };
        });
        using var http = new HttpClient(handler);
        using var asr = new DeepSeekAsrService(http);
        var fakeWav = new byte[128];
        fakeWav[0] = (byte)'R';

        var text = await asr.RecognizeAsync("sk-test-key", fakeWav, CancellationToken.None);

        Assert.Equal("你好小智，查一下天气", text);
        Assert.NotNull(captured);
        Assert.Equal(HttpMethod.Post, captured!.Method);
        Assert.Equal(DeepSeekAsrService.DefaultEndpoint, captured.RequestUri!.AbsoluteUri);
        Assert.Equal("Bearer", captured.Headers.Authorization!.Scheme);
        Assert.Equal("sk-test-key", captured.Headers.Authorization.Parameter);
        Assert.Contains("name=file", capturedBody);
        Assert.Contains("speech.wav", capturedBody);
    }

    [Fact]
    public async Task DeepSeekAsrService_RejectsMissingKeyAndHttpErrors()
    {
        using var handler = new StubHttpMessageHandler(_ => Task.FromResult(
            new HttpResponseMessage(HttpStatusCode.Unauthorized)
            {
                Content = new StringContent("invalid key", Encoding.UTF8, "text/plain")
            }));
        using var http = new HttpClient(handler);
        using var asr = new DeepSeekAsrService(http);
        var fakeWav = new byte[128];

        await Assert.ThrowsAsync<InvalidOperationException>(() => asr.RecognizeAsync("", fakeWav, CancellationToken.None));
        var error = await Assert.ThrowsAsync<InvalidOperationException>(() => asr.RecognizeAsync("sk-bad", fakeWav, CancellationToken.None));
        Assert.Contains("401", error.Message);
    }

    [Fact]
    public async Task DeepSeekChatService_SendsWebToolsThinkingAndContextAndSanitizesSpeech()
    {
        HttpRequestMessage? captured = null;
        string? capturedBody = null;
        using var handler = new StubHttpMessageHandler(async request =>
        {
            captured = request;
            capturedBody = await request.Content!.ReadAsStringAsync();
            return new HttpResponseMessage(HttpStatusCode.OK)
            {
                Content = new StringContent("""{"choices":[{"message":{"role":"assistant","reasoning_content":"先查天气","content":" **今天北京晴**[1]，气温 22 度[2,3]。 "}}]}""", Encoding.UTF8, "application/json")
            };
        });
        using var http = new HttpClient(handler);
        using var chat = new DeepSeekChatService(http);

        var options = new DeepSeekChatOptions(
            Model: "deepseek-flash",
            EnableWebSearch: true,
            EnableThinking: true,
            LiveContext: "用户所在/配置城市：北京");
        var answer = await chat.ChatAsync("sk-ds-key", "今天天气怎么样", options, CancellationToken.None);

        Assert.Equal("今天北京晴，气温 22 度。", answer);
        Assert.NotNull(captured);
        Assert.Equal(DeepSeekChatService.DefaultEndpoint, captured!.RequestUri!.AbsoluteUri);
        Assert.Equal("Bearer", captured.Headers.Authorization!.Scheme);
        Assert.Equal("sk-ds-key", captured.Headers.Authorization.Parameter);
        using var reqJson = System.Text.Json.JsonDocument.Parse(capturedBody!);
        Assert.Equal("deepseek-flash", reqJson.RootElement.GetProperty("model").GetString());
        Assert.Equal("enabled", reqJson.RootElement.GetProperty("thinking").GetProperty("type").GetString());
        var tools = reqJson.RootElement.GetProperty("tools");
        Assert.Equal("deepseek_web_search", tools[0].GetProperty("type").GetString());
        Assert.Equal("deepseek_read_url", tools[1].GetProperty("type").GetString());
        var messages = reqJson.RootElement.GetProperty("messages");
        Assert.Contains("北京", messages[0].GetProperty("content").GetString());
        Assert.Equal("今天天气怎么样", messages[messages.GetArrayLength() - 1].GetProperty("content").GetString());
    }

    [Fact]
    public async Task DeepSeekChatService_FallsBackWhenToolsUnsupported()
    {
        var calls = 0;
        using var handler = new StubHttpMessageHandler(async request =>
        {
            calls++;
            var body = await request.Content!.ReadAsStringAsync();
            if (calls == 1)
            {
                Assert.Contains("deepseek_web_search", body);
                return new HttpResponseMessage(HttpStatusCode.BadRequest)
                {
                    Content = new StringContent("tools not supported for this model", Encoding.UTF8, "text/plain")
                };
            }

            Assert.DoesNotContain("deepseek_web_search", body);
            return new HttpResponseMessage(HttpStatusCode.OK)
            {
                Content = new StringContent("""{"choices":[{"message":{"role":"assistant","content":"已降级回答"}}]}""", Encoding.UTF8, "application/json")
            };
        });
        using var http = new HttpClient(handler);
        using var chat = new DeepSeekChatService(http);

        var answer = await chat.ChatAsync("sk-ds-key", "你好", new DeepSeekChatOptions("deepseek-chat", true, false), CancellationToken.None);

        Assert.Equal(2, calls);
        Assert.Equal("已降级回答", answer);
    }

    [Fact]
    public void ScheduleContextFormatter_FormatsUpcomingDeviceAndIcsSchedules()
    {
        var today = new DateTime(2026, 12, 2);
        const string deviceJson = """
        {
          "items": [
            {"date":"2026-12-01","time":"09:00","title":"昨天的旧会"},
            {"date":"2026-12-03","time":"14:00","end_time":"15:00","title":"项目评审","location":"302会议室"},
            {"date":"2026-12-02","time":"16:30","title":"取快递"},
            {"start":"2026-12-04T00:00:00","all_day":true,"summary":"团队团建"},
            {"date":"2026-12-30","time":"10:00","title":"月底远期事项"}
          ]
        }
        """;

        var fromDevice = DeviceManagementViewModel.FormatDeviceSchedulesForContext(deviceJson, today);
        Assert.Equal(3, fromDevice.Count);
        Assert.Equal("2026-12-02（今天） 16:30 取快递", fromDevice[0]);
        Assert.Equal("2026-12-03（明天） 14:00-15:00 项目评审（地点：302会议室）", fromDevice[1]);
        Assert.Equal("2026-12-04（后天） 全天 团队团建", fromDevice[2]);

        var previews = new[]
        {
            new IcsEventPreview
            {
                Start = new DateTime(2026, 12, 2, 18, 0, 0),
                End = new DateTime(2026, 12, 2, 19, 30, 0),
                Summary = "健身",
                Location = "健身房",
                AllDay = false
            }
        };
        var fromIcs = DeviceManagementViewModel.FormatIcsPreviewsForContext(previews, today);
        Assert.Single(fromIcs);
        Assert.Equal("2026-12-02（今天） 18:00 - 19:30 健身（地点：健身房）", fromIcs[0]);
    }

    [Fact]
    public void DeviceVoiceConfig_DeserializesFullConfigAndRuntimeSnapshot()
    {
        const string json = """
        {
          "ok": true,
          "enabled": true,
          "wake_mode": "esp_sr",
          "asr_endpoint": "https://api.deepseek.com/v1/tools/asr",
          "chat_endpoint": "https://api.deepseek.com/chat/completions",
          "chat_model": "deepseek-flash",
          "api_key_set": true,
          "api_key_dedicated": false,
          "web_search": true,
          "thinking": false,
          "continuous": true,
          "tts_endpoint": "",
          "tts_key_set": false,
          "tts_model": "tts-1",
          "tts_voice": "alloy",
          "volume": 80,
          "runtime": {
            "running": true,
            "sr_ready": true,
            "awake": false,
            "state": "idle",
            "message": "说“牢大”语音唤醒",
            "last_transcript": "今天天气怎么样",
            "last_reply": "金湾今天多云 23 度。",
            "turns": 2
          }
        }
        """;

        var cfg = System.Text.Json.JsonSerializer.Deserialize<DeviceVoiceConfig>(json);
        Assert.NotNull(cfg);
        Assert.True(cfg!.Enabled);
        Assert.Equal("esp_sr", cfg.WakeMode);
        Assert.Equal("deepseek-flash", cfg.ChatModel);
        Assert.True(cfg.ApiKeySet);
        Assert.False(cfg.ApiKeyDedicated);
        Assert.Equal(80, cfg.Volume);
        Assert.True(cfg.Runtime.SrReady);
        Assert.Equal(2, cfg.Runtime.Turns);
        Assert.Equal("金湾今天多云 23 度。", cfg.Runtime.LastReply);
    }

    private sealed class StubHttpMessageHandler(Func<HttpRequestMessage, Task<HttpResponseMessage>> respond) : HttpMessageHandler
    {
        protected override Task<HttpResponseMessage> SendAsync(HttpRequestMessage request, CancellationToken cancellationToken)
            => respond(request);
    }
}
