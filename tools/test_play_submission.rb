# Exercise the Fastfile with a fake Play action; never contact Google.
require "fileutils"
require "tmpdir"

class PlaySubmissionHarness
  attr_reader :lanes, :uploads
  attr_accessor :upload_error

  def initialize
    @lanes = {}
    @uploads = []
  end

  def skip_docs; end
  def default_platform(*); end
  def desc(*); end

  def platform(*)
    yield
  end

  def lane(name, &block)
    @lanes[name] = block
  end

  def upload_to_play_store(**options)
    raise upload_error if upload_error

    @uploads << options
  end
end

module UI
  def self.user_error!(message)
    raise message
  end
end

Dir.mktmpdir do |root|
  FileUtils.mkdir_p([File.join(root, "fastlane", "metadata", "android"), File.join(root, "release-notes")])
  FileUtils.cp(File.expand_path("../fastlane/Fastfile", __dir__), File.join(root, "fastlane"))
  File.write(File.join(root, "app.aab"), "bundle")
  File.write(File.join(root, "release-notes", "1.0.0.txt"), "Playback starts faster.\n")

  harness = PlaySubmissionHarness.new
  fastfile = File.join(root, "fastlane", "Fastfile")
  harness.instance_eval(File.read(fastfile), fastfile)
  release = harness.lanes.fetch(:release)

  release.call({ aab: "app.aab", version: "1.0.0" })
  options = harness.uploads.last
  raise "Review submission must be requested explicitly" unless options[:changes_not_sent_for_review] == false
  raise "Draft fallback must be disabled" unless options[:rescue_changes_not_sent_for_review] == false
  raise "Wrong track" unless options[:track] == "production" && options[:release_status] == "completed"
  raise "Wrong artifact" unless options[:aab] == File.join(File.realpath(root), "app.aab")

  begin
    release.call({ aab: "app.aab", version: "1.0.1" })
  rescue RuntimeError => error
    raise unless error.message.include?("release-notes/1.0.1.txt")
  else
    raise "Missing release notes must stop the release"
  end
  raise "Nothing may be uploaded without release notes" unless harness.uploads.length == 1

  harness.upload_error = RuntimeError.new("Google Play requires manual review submission")
  begin
    release.call({ aab: "app.aab", version: "1.0.0" })
  rescue RuntimeError => error
    raise unless error.equal?(harness.upload_error)
  else
    raise "Submission errors must fail the lane"
  end
end

puts "Play submission policy passed; missing notes and submission errors stop the release."
