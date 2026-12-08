#!/usr/bin/env python3
"""NJUPT 校园网自动登录脚本 (PC 版, Selenium)。

凭据从环境变量读取, 不要写死在代码里:

    export PORTAL_ACCOUNT="学号"
    export PORTAL_PASSWORD="密码"
    export PORTAL_ISP="@cmcc"          # 可选, 默认 @cmcc
    export PORTAL_URL="https://p.njupt.edu.cn/a79.htm"   # 可选
    export CHROMEDRIVER_PATH="/path/to/chromedriver"     # 可选, 默认走 PATH

用法:
    python3 autologin.py
"""

import os
import sys
import time

from selenium import webdriver
from selenium.webdriver.chrome.service import Service
from selenium.webdriver.common.by import By
from selenium.webdriver.support import expected_conditions as EC
from selenium.webdriver.support.ui import Select, WebDriverWait

PORTAL_URL = os.environ.get("PORTAL_URL", "https://p.njupt.edu.cn/a79.htm")
PORTAL_ACCOUNT = os.environ.get("PORTAL_ACCOUNT", "")
PORTAL_PASSWORD = os.environ.get("PORTAL_PASSWORD", "")
PORTAL_ISP = os.environ.get("PORTAL_ISP", "@cmcc")
CHROMEDRIVER_PATH = os.environ.get("CHROMEDRIVER_PATH", "")


def network_online() -> bool:
    return os.system("ping -c 3 www.baidu.com > /dev/null 2>&1") == 0


def login() -> None:
    options = webdriver.ChromeOptions()
    options.add_argument("--headless=new")
    options.add_argument("--disable-gpu")
    options.add_argument("--no-sandbox")
    options.add_argument("--disable-dev-shm-usage")
    options.add_experimental_option("excludeSwitches", ["enable-logging"])

    service = Service(executable_path=CHROMEDRIVER_PATH) if CHROMEDRIVER_PATH else Service()
    driver = webdriver.Chrome(options=options, service=service)
    try:
        driver.get(PORTAL_URL)
        wait = WebDriverWait(driver, 10)

        # 学号
        user_elem = wait.until(EC.presence_of_element_located(
            (By.XPATH, '/html/body/div/div/div[2]/div[4]/form/input[3]')
        ))
        user_elem.send_keys(PORTAL_ACCOUNT)

        # 密码
        pwd_elem = wait.until(EC.presence_of_element_located(
            (By.XPATH, '/html/body/div/div/div[2]/div[4]/form/input[4]')
        ))
        pwd_elem.send_keys(PORTAL_PASSWORD)

        # 运营商下拉
        sel_elem = wait.until(EC.presence_of_element_located(
            (By.XPATH, '//select[@name="ISP_select"]')
        ))
        Select(sel_elem).select_by_value(PORTAL_ISP)

        # 登录按钮
        login_btn = wait.until(EC.presence_of_element_located(
            (By.XPATH, '/html/body/div/div/div[2]/div[4]/form/input[2]')
        ))
        login_btn.click()

        print(time.strftime("%Y-%m-%d %H:%M:%S", time.localtime()),
              "[NJUPT] 已提交登录请求")
        time.sleep(2)
    finally:
        driver.quit()


def main() -> int:
    if not PORTAL_ACCOUNT or not PORTAL_PASSWORD:
        print("请先设置环境变量 PORTAL_ACCOUNT 和 PORTAL_PASSWORD", file=sys.stderr)
        return 1

    if network_online():
        print(time.strftime("%Y-%m-%d %H:%M:%S", time.localtime()), "网络已连接")
        return 0

    print(time.strftime("%Y-%m-%d %H:%M:%S", time.localtime()), "网络断开, 正在连接...")
    login()
    return 0


if __name__ == "__main__":
    sys.exit(main())
