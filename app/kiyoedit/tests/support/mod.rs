use serde_json::{json, Value};
use std::io::{BufRead, BufReader, Write};
use std::path::Path;
use std::process::{Child, ChildStdin, ChildStdout, Command, Stdio};

pub fn ffmpeg(args: &[&str]) -> Vec<u8> {
    let output = Command::new("ffmpeg")
        .args(["-hide_banner", "-loglevel", "error", "-nostdin"])
        .args(args)
        .output()
        .expect("ffmpeg is required for media integration tests");
    assert!(
        output.status.success(),
        "ffmpeg {args:?}: {}",
        String::from_utf8_lossy(&output.stderr)
    );
    output.stdout
}

pub fn make_video(path: &Path, color: &str, tone: u32, black_intro: bool) {
    let mut args = vec!["-f", "lavfi", "-i"];
    let video = format!("color=c={color}:s=96x64:r=30000/1001:d=3.003");
    let audio = format!("sine=frequency={tone}:sample_rate=48000:duration=3.003");
    args.extend([&video, "-f", "lavfi", "-i", &audio]);
    if black_intro {
        args.extend(["-vf", "drawbox=c=black:t=fill:enable='lt(t,0.5)'"]);
    }
    args.extend([
        "-c:v",
        "libx264",
        "-threads",
        "1",
        "-c:a",
        "aac",
        path.to_str().unwrap(),
    ]);
    ffmpeg(&args);
}

pub struct Client {
    child: Child,
    input: ChildStdin,
    output: BufReader<ChildStdout>,
}

impl Client {
    pub fn start() -> Self {
        let mut child = Command::new(env!("CARGO_BIN_EXE_kiyoedit"))
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .spawn()
            .unwrap();
        let input = child.stdin.take().unwrap();
        let output = BufReader::new(child.stdout.take().unwrap());
        Self {
            child,
            input,
            output,
        }
    }

    pub fn exchange(&mut self, request: Value) -> Value {
        self.send(json!({"protocol": "VECP", "version": "0.1", "request": request}))
    }

    pub fn send(&mut self, envelope: Value) -> Value {
        writeln!(self.input, "{envelope}").unwrap();
        let mut line = String::new();
        self.output.read_line(&mut line).unwrap();
        serde_json::from_str(&line).unwrap()
    }

    pub fn call(&mut self, request: Value) -> Value {
        let response = self.exchange(request);
        assert!(response.get("result").is_some(), "{response}");
        response["result"].clone()
    }
}

impl Drop for Client {
    fn drop(&mut self) {
        let _ = self.child.kill();
        let _ = self.child.wait();
    }
}
