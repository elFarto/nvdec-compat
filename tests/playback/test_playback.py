"""Hardware-independent checks for the playback matrix."""
from pathlib import Path
import os
import unittest
from unittest.mock import patch

from playback import chrome_flags, environment, main, verify


class Playback(unittest.TestCase):
    module = Path('/build/nvidia_drv_video.so')
    success = 'nv-va: debug: nv_va_end_picture: vaEndPicture context 0x1a -> 0 (decode 1, DRM 129)'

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


if __name__ == '__main__':
    unittest.main()
