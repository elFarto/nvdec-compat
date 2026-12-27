"""Hardware-independent checks for the playback matrix."""
from pathlib import Path
import os
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from playback import (browser_media, browser_page, chrome_flags, environment, ffmpeg,
                      inventory, main, unsupported_profile, va_profile, verify)


class Playback(unittest.TestCase):
    module = Path('/build/nvidia_drv_video.so')
    success = 'nv-va: debug: nv_va_end_picture: vaEndPicture context 0x1a -> 0 (decode 1, DRM 129)'

    def test_inventory(self):
        with TemporaryDirectory() as directory:
            build = Path(directory)
            compat = build / 'compat'
            va = build / 'va-samples'
            web = build / 'codec-test/videos'
            for folder in (compat, va, web):
                folder.mkdir(parents=True)
            inputs = [compat / 'av1-key.ivf', va / 'h263-va-short-0.avi',
                      va / 'wmv3-va-SMM0015.rcv', web / 'h264-high.mp4',
                      web / 'vp8-8.webm', web / 'h263-baseline.3gp']
            for path in inputs + [compat / 'mpeg1-ipb.ts', compat / 'av1-key.raw', va / 'h264-va-test.nv12']:
                path.touch()
            with patch('playback.SAMPLES', compat):
                self.assertEqual(inventory(build), {path.name: path for path in inputs})
                (va / 'av1-key.ivf').touch()
                with self.assertRaises(ValueError):
                    inventory(build)

    @patch('playback.program', return_value='ffmpeg')
    def test_ffmpeg_requires_va_frames(self, _program):
        cmd = ffmpeg(Path('h264-high422.mp4'), 'h264', '/dev/dri/renderD128')
        self.assertEqual(cmd[cmd.index('-vf') + 1], 'format=vaapi,hwmap=mode=read,format=drm_prime')

    def test_browser_containers(self):
        with TemporaryDirectory() as directory:
            for codec, ext in [('h264', 'mp4'), ('vp8', 'webm')]:
                sample = Path(directory) / f'{codec}-test.{ext}'
                sample.write_bytes(b'abc')
                self.assertEqual(browser_media(sample, codec, Path(directory)), f'data:video/{ext};base64,YWJj')

    def test_browser_page_names_test(self):
        page = browser_page('firefox-0@129-default-h264<ip>.h264', 'data:video/mp4;base64,YWJj')
        self.assertIn(b'<title>firefox-0@129-default-h264&lt;ip&gt;.h264</title>', page)
        self.assertIn(b'data:video/mp4;base64,YWJj', page)

    def test_chrome_skips_split_planes(self):
        with self.assertRaises(SystemExit) as result:
            main('chrome', '0@128', 'custom+GST_DEBUG=2+NVD_SPLIT_PLANES=1', 'h264-ip.h264', self.module)
        self.assertEqual(result.exception.code, 77)

    def test_chrome_flags(self):
        x11 = chrome_flags({'DISPLAY': ':0'})
        self.assertEqual(x11, ['--enable-features=Vulkan,DefaultANGLEVulkan,VulkanFromANGLE,'
                               'AcceleratedVideoDecodeLinuxGL,AcceleratedVideoDecodeLinuxZeroCopyGL,'
                               'VaapiOnNvidiaGPUs,VaapiIgnoreDriverChecks'])
        env = {'DISPLAY': ':0', 'WAYLAND_DISPLAY': 'wayland-0'}
        flags = chrome_flags(env)
        self.assertIn('--ozone-platform=wayland', flags)
        self.assertIn('--use-angle=gl', flags)
        self.assertIn('--disable-features=Vulkan', flags)
        self.assertNotIn('--disable-gpu-sandbox', flags)
        env['NV_TEST_DISABLE_GPU_SANDBOX'] = '1'
        self.assertIn('--disable-gpu-sandbox', chrome_flags(env))

    def test_route(self):
        verify(self.success, '1', '129')
        verify(self.success, 'auto', '129')
        for gpu, node in [('0', '129'), ('1', '130')]:
            with self.assertRaises(RuntimeError):
                verify(self.success, gpu, node)

    def test_crash_after_submission(self):
        for message in [':FATAL:base/files/scoped_file.cc:45]', 'GPU process exited unexpectedly']:
            with self.assertRaises(RuntimeError):
                verify(self.success + '\n' + message, '1', '129')

    def test_fallback(self):
        for output in ['', 'selected decode gpu_id 0x900 (minor 1)', self.success.replace('-> 0', '-> 1')]:
            with self.assertRaises(RuntimeError):
                verify(output, '1', '129')

    @patch.dict(os.environ, NVD_GPU='7', NVD_SPLIT_PLANES='1')
    def test_environment(self):
        env, _, _ = environment('auto@128', 'default', self.module)
        self.assertNotIn('NVD_GPU', env)
        self.assertNotIn('NVD_SPLIT_PLANES', env)
        env, _, _ = environment('1@129', 'split+NVD_SPLIT_PLANES=1+GST_DEBUG=2', self.module)
        self.assertEqual(env['NVD_GPU'], '1')
        self.assertEqual(env['NVD_SPLIT_PLANES'], '1')
        self.assertEqual(env['GST_DEBUG'], '2')
        self.assertEqual(env['LIBVA_DRIVERS_PATH'], '/build')

    def test_invalid_configuration(self):
        for route, variant in [('0', 'default'), ('0@129', 'bad+NVD_GPU=1'), ('1@128', 'bad+NV_LOG=off')]:
            with self.assertRaises(ValueError):
                environment(route, variant, self.module)

    def test_profile_mapping(self):
        cases = [
            ({'codec_name': 'av1', 'profile': 'Main', 'pix_fmt': 'yuv420p10le'}, 32),
            ({'codec_name': 'vp8', 'profile': '0', 'pix_fmt': 'yuv420p'}, 14),
            ({'codec_name': 'vp9', 'profile': 'Profile 2', 'pix_fmt': 'yuv420p12le'}, 21),
            ({'codec_name': 'h264', 'profile': 'High 10', 'pix_fmt': 'yuv420p10le'}, 36),
            ({'codec_name': 'hevc', 'profile': 'Rext', 'pix_fmt': 'yuv422p10le'}, 24),
            ({'codec_name': 'hevc', 'profile': 'Main', 'pix_fmt': 'yuv420p'}, 17),
        ]
        for stream, expected in cases:
            self.assertEqual(va_profile(stream), expected)
        self.assertIsNone(va_profile({'codec_name': 'av1', 'profile': 'Experimental'}))

    @patch('playback.sample_profile', return_value=21)
    @patch('playback.driver_profiles', return_value={17, 19})
    def test_unsupported_profile(self, _profiles, _sample):
        self.assertEqual(unsupported_profile({}, '/dev/dri/renderD128', Path('vp9-inter-10bit.ivf')),
                         'VAProfileVP9Profile2')

    @patch('playback.sample_profile', return_value=19)
    @patch('playback.driver_profiles', return_value={17, 19})
    def test_supported_profile(self, _profiles, _sample):
        self.assertIsNone(unsupported_profile({}, '/dev/dri/renderD128', Path('vp9-inter.ivf')))

    @patch('playback.sample_profile', return_value=19)
    @patch('playback.driver_profiles', return_value=None)
    def test_unknown_driver_profiles(self, _profiles, _sample):
        self.assertIsNone(unsupported_profile({}, '/dev/dri/renderD128', Path('vp9-inter.ivf')))


if __name__ == '__main__':
    unittest.main()
