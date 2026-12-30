#include "thumbnail.hpp"

#include <chrono>
#include <iostream>
#include <iomanip>

int shellRegistration(bool install, bool dryRun, bool associate=true, bool thumbnails=true, bool configure=false);

int wmain(int argc, wchar_t** argv) try {
  SetConsoleOutputCP(CP_UTF8);
  struct Apartment {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
  } apartment;
  if (argc==4 && !wcscmp(argv[1],L"--configure")) {
    for (int i=2;i<4;++i)
      if (wcscmp(argv[i],L"1") && wcscmp(argv[i],L"0")) return 2;
    return shellRegistration(true,false,argv[2][0]==L'1',argv[3][0]==L'1',true);
  }
  if (argc == 2) {
    if (!wcscmp(argv[1], L"--install")) return shellRegistration(true, false);
    if (!wcscmp(argv[1], L"--uninstall")) return shellRegistration(false, false);
    if (!wcscmp(argv[1], L"--check")) return shellRegistration(true, true);
  }
  bool refresh = false, scan = false;
  int first = 1;
  for (; first < argc; ++first) {
    if (!wcscmp(argv[first], L"--refresh")) refresh = true;
    else if (!wcscmp(argv[first], L"--scan")) scan = true;
    else break;
  }
  if (first >= argc) {
    std::cout << "TuffThumb.exe [--scan] [--refresh] FILE [FILE ...]\n"
                 "TuffThumb.exe --install | --uninstall | --check\n";
    return 2;
  }
  int failures = 0;
  const auto jar = thumb::findJar(thumb::moduleDirectory(nullptr));
  thumb::Session session;
  for (int i = first; i < argc; ++i) {
    try {
      using namespace std::chrono;
      auto start = steady_clock::now();
      auto result = session.file(argv[i], jar, refresh, scan);
      auto ms = duration<double, std::milli>(steady_clock::now()-start).count();
      std::cout << (result.hit ? "hit" : result.reused ? "warm" : "cold") << "  "
                << std::fixed << std::setprecision(2) << ms << " ms  256x256"
                << (result.hit ? "  " : " 16 spp  ")
                << tuff::vkc::utf8FromWide(result.png.wstring()) << std::endl;
    } catch (const std::exception& e) {
      std::cerr << tuff::vkc::utf8FromWide(argv[i]) << "  " << e.what() << std::endl;
      ++failures;
    }
  }
  return failures ? 1 : 0;
} catch (const std::exception& e) {
  std::cerr << e.what() << std::endl;
  return 1;
}
