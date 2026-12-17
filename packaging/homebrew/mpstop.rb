# Template for the formula published in the Homebrew tap.
# scripts/formula.sh fills in @URL@ and @SHA256@ for a release.
class Mpstop < Formula
  desc "Interactive GPU monitor for Apple Silicon (Metal/MPS), in the spirit of nvtop"
  homepage "https://github.com/ramz-021002/mpstop"
  url "@URL@"
  sha256 "@SHA256@"
  license "MIT"
  head "https://github.com/ramz-021002/mpstop.git", branch: "main"

  depends_on arch: :arm64
  depends_on :macos

  def install
    system "make", "install", "PREFIX=#{prefix}", "VERSION=#{version}"
  end

  test do
    assert_match "mpstop #{version}", shell_output("#{bin}/mpstop --version")
    assert_match "--json", shell_output("#{bin}/mpstop --help")
  end
end
