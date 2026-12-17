# Template for the Homebrew tap. Fill in SHA256 after tagging v0.1.0.
class Closedisc < Formula
  desc "Inspect, test and finalize optical discs"
  homepage "https://github.com/SebastianKumor/closedisc"
  url "https://github.com/SebastianKumor/closedisc/archive/refs/tags/v0.1.0.tar.gz"
  sha256 "SHA256"
  license "GPL-2.0-only"

  depends_on :macos

  def install
    system "make", "install", "PREFIX=#{prefix}"
  end

  test do
    assert_match version.to_s, shell_output("#{bin}/closedisc --version")
  end
end
